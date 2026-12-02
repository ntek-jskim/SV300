#if 1

#include <RTL.h>  
#include "stdio.h"
#include "string.h"
#include "File_Config.h"
#include "terminal.h"
#include "stdlib.h"
#include "time.h"
#include "meter.h"
#include "debug.h"
#include "os_port.h"

static uint8_t s_fsMounted;
void init_directory(void);

extern int  debug_getchar();
extern int readchar();
extern void SystemCoreClockUpdate();
extern void selectMeter(int id);
extern void deSelectMeter(int id);
extern uint32_t RTC_GetTimeUTC(void);
#include "ade9000.h"	/* ADE_STATUS, getAdeStatus() */
#include "snmp_cfg.h"	/* SNMPCFG */

/* Local variables */
static char in_line[160];

/* Local constants */
static const char intro[] =
  "\n\n\n\n\n\n\n\n"
  "+-----------------------------------------------------------------------+\n"
  "|                SD/MMC Card File Manipulation example                  |\n";

static const char help[] = 
  "+ command ------------------+ function ---------------------------------+\n"
  "| CAP \"fname\" [/A]          | captures serial data to a file            |\n"
  "|                           |  [/A option appends data to a file]       |\n"
  "| FILL \"fname\" [nnnn]       | create a file filled with text            |\n"
  "|                           |  [nnnn - number of lines, default=1000]   |\n"
  "| TYPE \"fname\"              | displays the content of a text file       |\n"
  "| REN \"fname1\" \"fname2\"     | renames a file 'fname1' to 'fname2'       |\n"
  "| COPY \"fin\" [\"fin2\"] \"fout\"| copies a file 'fin' to 'fout' file        |\n"
  "|                           |  ['fin2' option merges 'fin' and 'fin2']  |\n"
  "| DEL \"fname\"               | deletes a file                            |\n"
  "| DIR [\"mask\"]              | displays a list of files in the directory |\n"
  "| FORMAT [label [/FAT32]]   | formats the device                        |\n"
  "|                           | [/FAT32 option selects FAT32 file system] |\n"
  "| HELP  or  ?               | displays this help                        |\n"
  "+---------------------------+-------------------------------------------+\n";

/*-----------------------------------------------------------------------------
 *        Print size in dotted fomat
 *----------------------------------------------------------------------------*/
static void dot_format (U64 val, char *sp) {

  if (val >= (U64)1e12) {
    sp += sprintf (sp,"%d.",(U32)(val/(U64)1e12));
    val %= (U64)1e12;
    sp += sprintf (sp,"%03d.",(U32)(val/(U64)1e9));
    val %= (U64)1e9;
    sp += sprintf (sp,"%03d.",(U32)(val/(U64)1e6));
    val %= (U64)1e6;
    sprintf (sp,"%03d.%03d",(U32)(val/1000),(U32)(val%1000));
    return;
  }
  if (val >= (U64)1e9) {
    sp += sprintf (sp,"%d.",(U32)(val/(U64)1e9));
    val %= (U64)1e9;
    sp += sprintf (sp,"%03d.",(U32)(val/(U64)1e6));
    val %= (U64)1e6;
    sprintf (sp,"%03d.%03d",(U32)(val/1000),(U32)(val%1000));
    return;
  }
  if (val >= (U64)1e6) {
    sp += sprintf (sp,"%d.",(U32)(val/(U64)1e6));
    val %= (U64)1e6;
    sprintf (sp,"%03d.%03d",(U32)(val/1000),(U32)(val%1000));
    return;
  }
  if (val >= 1000) {
    sprintf (sp,"%d.%03d",(U32)(val/1000),(U32)(val%1000));
    return;
  }
  sprintf (sp,"%d",(U32)(val));
}

/*-----------------------------------------------------------------------------
 *        Process input string for long or short name entry
 *----------------------------------------------------------------------------*/
static char *get_entry (char *cp, char **pNext) {
  char *sp, lfn = 0, sep_ch = ' ';

  if (cp == NULL) {                           /* skip NULL pointers           */
    *pNext = cp;
    return (cp);
  }

  for ( ; *cp == ' ' || *cp == '\"'; cp++) {  /* skip blanks and starting  "  */
    if (*cp == '\"') { sep_ch = '\"'; lfn = 1; }
    *cp = 0;
  }
 
  for (sp = cp; *sp != CR && *sp != LF && *sp != 0; sp++) {
    if ( lfn && *sp == '\"') break;
    if (!lfn && *sp == ' ' ) break;
  }

  for ( ; *sp == sep_ch || *sp == CR || *sp == LF; sp++) {
    *sp = 0;
    if ( lfn && *sp == sep_ch) { sp ++; break; }
  }

  *pNext = (*sp) ? sp : NULL;                 /* next entry                   */
  return (cp);
}


/*-----------------------------------------------------------------------------
 *        Capture serial data to file
 *----------------------------------------------------------------------------*/
static void cmd_capture (char *par) {
  char *fname,*next;
  BOOL append,esc;
  U32  cnt;
  FILE *f;

  fname = get_entry (par, &next);
  if (fname == NULL) {
    printf ("\nFilename missing.\n");
    return;
  }
  append = __FALSE;
  if (next) {
    par = get_entry (next, &next);
    if ((strcmp (par, "/A") == 0) ||(strcmp (par, "/a") == 0)) {
      append = __TRUE;
    }
    else {
      printf ("\nCommand error.\n");
      return;
    }
  }
  printf ((append) ? "\nAppend data to file %s" :
                     "\nCapture data to file %s", fname);
  printf("\nPress ESC to stop.\n");
  f = fopen (fname,append ? "a" : "w"); /* open a file for writing            */
  if (f == NULL) {
    printf ("\nCan not open file!\n");  /* error when trying to open file     */
    return;
  }
  esc = __FALSE;
  do {
    cnt = getline (in_line, sizeof (in_line));
    if (cnt) {
      if (in_line[cnt-1] == ESC) {
        in_line[cnt-1] = 0;
        esc = __TRUE;
      }
      fputs (in_line, f);
    }
  } while (esc == __FALSE);
  fclose (f);                         /* close the output file                */
  printf ("\nFile closed.\n");
}

/*-----------------------------------------------------------------------------
 *        Format Device
 *----------------------------------------------------------------------------*/
static void cmd_format (char *par) {
  char *label,*next,*opt;
  char arg[20];
  U32 retv;

  label = get_entry (par, &next);
  if (label == NULL) {
    label = "KEIL";
  }
  strcpy (arg, label);
  opt = get_entry (next, &next);
  if (opt != NULL) {
    if ((strcmp (opt, "/FAT32") == 0) ||(strcmp (opt, "/fat32") == 0)) {
      strcat (arg, "/FAT32");
    }
  }
  printf ("\nFormat Flash Memory Card? [Y/N]\n");
  while ((retv = readchar()) == 0);
  if (retv == 'y' || retv == 'Y') {
    int fmtOk;

    /* Meter/Alarm/PostScan 동시 fopen 시 FAT 손상 — FORMAT 구간만 전 태스크 정지 */
    fsFileLock();
    osSuspendAllTasks();
    fmtOk = (fformat(arg) == 0);
    if (fmtOk) {
      s_fsMounted = 1;
      init_directory();
    } else {
      s_fsMounted = 0;
    }
    osResumeAllTasks();
    fsFileUnlock();

    if (fmtOk) {
      printf ("Memory Card Formatted.\n");
      printf ("Card Label is %s\n",label);
    }
    else {
      printf ("Formatting failed.\n");
    }
  }
}

/*-----------------------------------------------------------------------------
 *        Create a file and fill it with some text
 *----------------------------------------------------------------------------*/
static void cmd_fill (char *par) {
  char *fname, *next;
  FILE *f;
  int i,cnt = 1000;

  fname = get_entry (par, &next);
  if (fname == NULL) {
    printf ("\nFilename missing.\n");
    return;
  }
  if (next) {
    par = get_entry (next, &next);
    if (sscanf (par,"%d", &cnt) == 0) {
      printf ("\nCommand error.\n");
      return;
    }
  }

  f = fopen (fname, "w");               /* open a file for writing            */
  if (f == NULL) {
    printf ("\nCan not open file!\n");  /* error when trying to open file     */
    return;
  } 
  for (i = 0; i < cnt; i++)  {
    fprintf (f, "This is line # %d in file %s\n", i, fname);
    if (!(i & 0x3FF)) printf("."); fflush (stdout);
  }
  fclose (f);                           /* close the output file              */
  printf ("\nFile closed.\n");
}

/*-----------------------------------------------------------------------------
 *        Read file and dump it to serial window
 *----------------------------------------------------------------------------*/
static void cmd_type (char *par) {
  char *fname,*next;
  FILE *f;
  int ch;

  fname = get_entry (par, &next);
  if (fname == NULL) {
    printf ("\nFilename missing.\n");
    return;
  }
  printf("\nRead data from file %s\n",fname);
  f = fopen (fname,"r");                /* open the file for reading          */
  if (f == NULL) {
    printf ("\nFile not found!\n");
    return;
  }
 
  while ((ch = fgetc (f)) != EOF) {     /* read the characters from the file  */
    putchar (ch);                       /* and write them on the screen       */
  }
  fclose (f);                           /* close the input file when done     */
  printf ("\nFile closed.\n");
}

/*-----------------------------------------------------------------------------
 *        Rename a File
 *----------------------------------------------------------------------------*/
static void cmd_rename (char *par) {
  char *fname,*fnew,*next,dir;

  fname = get_entry (par, &next);
  if (fname == NULL) {
    printf ("\nFilename missing.\n");
    return;
  }
  fnew = get_entry (next, &next);
  if (fnew == NULL) {
    printf ("\nNew Filename missing.\n");
    return;
  }
  if (strcmp (fname,fnew) == 0) {
    printf ("\nNew name is the same.\n");
    return;
  }

  dir = 0;
  if (*(fname + strlen(fname) - 1) == '\\') {
    dir = 1;
  }

  if (frename (fname, fnew) == 0) {
    if (dir) {
      printf ("\nDirectory %s renamed to %s\n",fname,fnew);
    }
    else {
      printf ("\nFile %s renamed to %s\n",fname,fnew);
    }
  }
  else {
    if (dir) {
      printf ("\nDirectory rename error.\n");
    }
    else {
      printf ("\nFile rename error.\n");
    }
  }
}

/*-----------------------------------------------------------------------------
 *        Copy a File
 *----------------------------------------------------------------------------*/
static void cmd_copy (char *par) {
  char *fname,*fnew,*fmer,*next;
  FILE *fin,*fout;
  U32 cnt,total;
  char buf[512];
  BOOL merge;

  fname = get_entry (par, &next);
  if (fname == NULL) {
    printf ("\nFilename missing.\n");
    return;
  }
  fmer = get_entry (next, &next);
  if (fmer == NULL) {
    printf ("\nNew Filename missing.\n");
    return;
  }
  fnew = get_entry (next, &next);
  if (fnew != NULL) {
    merge = __TRUE;
  }
  else {
    merge = __FALSE;
    fnew = fmer;
  }
  if ((strcmp (fname,fnew) == 0)        ||
      (merge && strcmp (fmer,fnew) == 0)) {
    printf ("\nNew name is the same.\n");
    return;
  }

  fin = fopen (fname,"r");              /* open the file for reading          */
  if (fin == NULL) {
    printf ("\nFile %s not found!\n",fname);
    return;
  }

  if (merge == __FALSE) {
    printf ("\nCopy file %s to %s\n",fname,fnew);
  }
  else {
    printf ("\nCopy file %s, %s to %s\n",fname,fmer,fnew);
  }
  fout = fopen (fnew,"w");              /* open the file for writing          */
  if (fout == NULL) {
    printf ("\nFailed to open %s for writing!\n",fnew);
    fclose (fin);
    return;
  }

  total = 0;
  while ((cnt = fread (&buf, 1, 512, fin)) != 0) {
    fwrite (&buf, 1, cnt, fout);
    total += cnt;
  }
  fclose (fin);                         /* close input file when done         */

  if (merge == __TRUE) {
    fin = fopen (fmer,"r");             /* open the file for reading          */
    if (fin == NULL) {
      printf ("\nFile %s not found!\n",fmer);
    }
    else {
      while ((cnt = fread (&buf, 1, 512, fin)) != 0) {
        fwrite (&buf, 1, cnt, fout);
        total += cnt;
      }
      fclose (fin);
    }
  }
  fclose (fout);
  dot_format (total, &buf[0]);
  printf ("\n%s bytes copied.\n", &buf[0]);
}

/*-----------------------------------------------------------------------------
 *        Delete a File
 *----------------------------------------------------------------------------*/
static void cmd_delete (char *par) {
  char *fname,*next,dir;

  fname = get_entry (par, &next);
  if (fname == NULL) {
    printf ("\nFilename missing.\n");
    return;
  }

  dir = 0;
  if (*(fname + strlen(fname) - 1) == '\\') {
    dir = 1;
  }

  fsFileLock();
  if (fdelete (fname) == 0) {
    if (dir) {
      printf ("\nDirectory %s deleted.\n",fname);
    }
    else {
      printf ("\nFile %s deleted.\n",fname);
    }
  }
  else {
    if (dir) {
      printf ("\nDirectory %s not found or not empty.\n",fname);
    }
    else {
      printf ("\nFile %s not found.\n",fname);
    }
  }
  fsFileUnlock();
}
/*-----------------------------------------------------------------------------
 *        Print a Directory
 *----------------------------------------------------------------------------*/
// 사용법
// list : dir
// 특정 Directory list : dir \DirectoryName\*
static void cmd_dir (char *par) {
  U64 fsize;
  U32 files,dirs,i;
  char temp[32],*mask,*next,ch;
  FINFO info;

  mask = get_entry (par, &next);
  if (mask == NULL) {
    mask = "*.*";
  } else if ((mask[1] == ':') && (mask[2] == 0)) {
    mask[2] = '*'; 
    mask[3] = '.'; 
    mask[4] = '*'; 
    mask[5] = 0; 
  } else if ((mask[2] == ':') && (mask[3] == 0)) {
    mask[3] = '*'; 
    mask[4] = '.'; 
    mask[5] = '*'; 
    mask[6] = 0; 
  }

  printf ("\nFile System Directory...");
  files = 0;
  dirs  = 0;
  fsize = 0;
  fsFileLock();
  info.fileID  = 0;
  while (ffind (mask,&info) == 0) {
    if (info.attrib & ATTR_DIRECTORY) {
      i = 0;
      while (strlen((const char *)info.name+i) > 41) {
        ch = info.name[i+41];
        info.name[i+41] = 0;
        printf ("\n%-41s", &info.name[i]);
        info.name[i+41] = ch;
        i += 41;
      }
      printf ("\n%-41s    <DIR>       ", &info.name[i]);
      printf ("  %02d.%02d.%04d  %02d:%02d",
               info.time.day, info.time.mon, info.time.year,
               info.time.hr, info.time.min);
      dirs++;
    }
    else {
      dot_format (info.size, &temp[0]);
      i = 0;
      while (strlen((const char *)info.name+i) > 41) {
        ch = info.name[i+41];
        info.name[i+41] = 0;
        printf ("\n%-41s", &info.name[i]);
        info.name[i+41] = ch;
        i += 41;
      }
      printf ("\n%-41s %14s ", &info.name[i], temp);
      printf ("  %02d.%02d.%04d  %02d:%02d",
               info.time.day, info.time.mon, info.time.year,
               info.time.hr, info.time.min);
      fsize += info.size;
      files++;
    }
  }
  if (info.fileID == 0) {
    printf ("\nNo files...");
  }
  else {
    dot_format (fsize, &temp[0]);
    printf ("\n              %9d File(s)    %21s bytes", files, temp);
  }
  dot_format (ffree(mask), &temp[0]);
  if (dirs) {
    printf ("\n              %9d Dir(s)     %21s bytes free.\n", dirs, temp);
  }
  else {
    printf ("\n%56s bytes free.\n",temp);
  }
  fsFileUnlock();
}




static void cmd_initQual(char *par) {
	FILE *fp=fopen("initqual.d", "wb");
	int i=0x1234;
	if (fp != NULL) {
		fwrite(&i, sizeof(i), 1, fp);
		fclose(fp);
	}
}


static void cmd_vgain(char *par) {
	setGainU(0, 220);
}

static void cmd_igain(char *par) {
	setGainI(0, 1.6);
}

static void cmd_phgain(char *par) {
	setGainPh(0);
}

static void cmd_wgain(char *par) {
	setGainW(0, 220, 1.6);
}

/* [26/11/10] In(ZCT) 진단: 설정·스케일·칩게인·오프셋모델과 단계별 값.
 *  In1 = 원시RMS×igscale(오프셋 전), cntl.In = 오프셋·기울기 차감 후, meter.In = ×zctScale/1000 */
static void cmd_indiag(char *par) {
	int id;
	for (id = 0; id < METER_CH_COUNT; id++) {
		printf("[INDIAG M%d] CT2=%d zctType=%d zctScale=%d pga_in=%d igscale=%e iscale=%e\n", id,
			db.ct[id].CT2, db.ct[id].zctType, db.ct[id].zctScale, meter[id].cntl.pga_ingain,
			meter[id].cntl.igscale, meter[id].cntl.iscale);
		printf("[INDIAG M%d] Ingain=%d In_offset=%e In_Slope=%e Iavg=%.4f\n", id,
			pcal->Ingain[id][0], pcal->In_offset[id][0], pcal->In_Slope[id][0], meter[id].meter.I[3]);
		printf("[INDIAG M%d] raw=%.0f In1=%.5f cntl.In=%.5f meter.In=%.5f Isum(calc)=%.5f\n", id,
			(meter[id].cntl.igscale > 0) ? meter[id].cntl.In1 / meter[id].cntl.igscale : 0.f,
			meter[id].cntl.In1, meter[id].cntl.In, meter[id].meter.In, meter[id].meter.Isum);
	}
}

/* [26/11/18] SNMP 설정 확인: 동작값(부팅 시 적용) + 저장값(pdb, 비밀번호 포함) + 저장 대기값(웹·Modbus로 바꿨지만 미저장/재부팅 전) */
static void snmpcfgPrint(const char *tag, const COMM_CFG *c) {
	printf("[SNMPCFG %s] en=%d ver=%d(0:v1/v2c 1:v1/v2c/v3 2:v3only) authProto=%d(0:SHA-1 1:SHA-256) trap=%d trapIp=%d.%d.%d.%d\n",
		tag, c->snmpEn, c->snmpVer, c->snmpV3AuthProto, c->trapEn,
		c->trap_ip[0], c->trap_ip[1], c->trap_ip[2], c->trap_ip[3]);
	printf("[SNMPCFG %s] community='%s' contact='%s' location='%s'\n", tag,
		c->snmpCommunity, c->snmpContact, c->snmpLocation);
	printf("[SNMPCFG %s] v3user='%s' authPass='%s'(%d) privPass='%s'(%d)\n", tag, c->snmpV3User,
		c->snmpV3AuthPass, (int)strlen(c->snmpV3AuthPass), c->snmpV3PrivPass, (int)strlen(c->snmpV3PrivPass));
}

static void cmd_snmpcfg(char *par) {
	const SNMP_CFG *a = snmpCfgActive();
	printf("[SNMPCFG run ] v3user='%s' %s %s engineBoots=%u community='%s'\n", a->v3User,
		(a->v3Flags & SNMP_V3F_AUTH) ? ((a->v3AuthProto == 4) ? "SHA-256" : "SHA-1") : "no-v3-user",
		(a->v3Flags & SNMP_V3F_PRIV) ? "authPriv(AES-128)" : ((a->v3Flags & SNMP_V3F_AUTH) ? "authNoPriv" : ""),
		(unsigned)a->engineBoots, a->community);
	snmpcfgPrint("saved", &pdb->comm);
	if (memcmp(&meter[0].setting.comm, &pdb->comm, sizeof(COMM_CFG)) != 0)
		snmpcfgPrint("edit ", &meter[0].setting.comm);	/* 통신 설정 중 무언가 저장 대기 — SNMP 외 항목일 수도 있음 */
}

static void cmd_clrvgain(char *par) {
	clrGainU(0);
}

static void cmd_clrigain(char *par) {
	clrGainI(0);
}

static void cmd_clrph(char *par) {
	clrGainPh(0);
}

static void cmd_clrwg(char *par) {
	clrGainW(0);
}

static void cmd_dcos(char *par) {
	setDcOffset(0);
	setDcOffset(1);
}

static void cmd_clrdcos(char *par) {
  clrDcOffset(0);
	clrDcOffset(1);
}

static void cmd_help (char *par) {
  printf (help);
}


static void cmd_datetime(char *par) {
	struct tm ltm;
	char *dt[6], *next;
	int i;
	time_t utc;
	uint32_t rtcUtc;

	dt[0] = get_entry(par, &next);
	if (par == NULL || *par == 0 || dt[0] == NULL || dt[0][0] == 0) {
		/* uLocalTime: tm_year=전체연도, tm_mon=1~12 */
		uLocalTime(&sysTick1s, &ltm);
		printf("Current (app): %04d-%02d-%02d %02d:%02d:%02d  unix=%lu\n",
		       ltm.tm_year, ltm.tm_mon, ltm.tm_mday,
		       ltm.tm_hour, ltm.tm_min, ltm.tm_sec,
		       (unsigned long)sysTick1s);
		rtcUtc = RTC_GetTimeUTC();
		uLocalTime(&rtcUtc, &ltm);
		printf("Current (RTC): %04d-%02d-%02d %02d:%02d:%02d  unix=%lu\n",
		       ltm.tm_year, ltm.tm_mon, ltm.tm_mday,
		       ltm.tm_hour, ltm.tm_min, ltm.tm_sec,
		       (unsigned long)rtcUtc);
		return;
	}

	par = next;
	for (i = 1; i < 6; i++) {
		if (par == NULL) {
			printf("\nDATETIME: need 6 integers (year month day hour min sec), or no args to show time.\n");
			return;
		}
		dt[i] = get_entry(par, &next);
		if (dt[i] == NULL || dt[i][0] == 0) {
			printf("\nDATETIME: need 6 integers (year month day hour min sec), or no args to show time.\n");
			return;
		}
		par = next;
	}

	memset(&ltm, 0, sizeof(ltm));
	ltm.tm_year = atoi(dt[0]) - 1900;
	ltm.tm_mon  = atoi(dt[1]) - 1;
	ltm.tm_mday = atoi(dt[2]);
	ltm.tm_hour = atoi(dt[3]);
	ltm.tm_min  = atoi(dt[4]);
	ltm.tm_sec  = atoi(dt[5]);

	if (ltm.tm_year < 0 || ltm.tm_mon < 0) {
		printf("Invalid Year(%d) or Month(%d) ...\n", ltm.tm_year, ltm.tm_mon);
		return;
	}

	utc = mktime(&ltm) - TZ_SEC;	/* [26/11/20] 입력은 로컬 시각 → UTC 로 저장 */

	printf("[%d-%d-%d, %d:%d:%d] local => UTC {%d}\n", ltm.tm_year+1900, ltm.tm_mon+1, ltm.tm_mday, ltm.tm_hour, ltm.tm_min, ltm.tm_sec, (int)utc);
	tickSet((uint32_t)utc, 0, 1);
	RTC_SetTimeUTC((uint32_t)utc);
}
// macset : 십진수로 입력한다 
// 2025-3-10, mac주소는 ChipId로 사용하고 실제입력한 값은 일련번호로 사용한다
static void cmd_macset(char *par) {
	char *next, *p;
	int temp, i;
	uint8_t mac[]={0,0,0,0};
	uint32_t sn[2];
	
	for (i=0; i<4; i++) {
		p =	get_entry (par, &next);
		if (p != NULL) {
			sscanf(p, "%d", &temp);		
			mac[i] = temp;
			par = next;
		}
		else {
			break;
		}
	}

	if (i == 4) {	
#if 1
    pcal->sn[0] = pcal->hwVer & 0x0000ffff;	// hwModel 미사용(삭제)
    pcal->sn[1] = (mac[0]<<24)&0xff000000;
    pcal->sn[1] |= (mac[1]<<16)&0x00ff0000;
    pcal->sn[1] |= (mac[2]<<8)&0x0000ff00;
    pcal->sn[1] |= (mac[3])&0x000000ff;

    storeHwSettings(pcal);
		printf("sn Address = %u:%u:%u:%u:%u:%u)\n", 
			pcal->sn[0]>>16, pcal->sn[0]&0xffff, (pcal->sn[1]>>24)&0xff, (pcal->sn[1]>>16)&0xff,(pcal->sn[1]>>8)&0xff,(pcal->sn[1])&0xff);
#else
	for (i=0; i<4; i++) pcal->mac[i] = mac[i];
		
	storeHwSettings(pcal);
	printf("MAC Address = %d:%d:%d:%d (%02x:%02x:%02x:%02x)\n", 
		pcal->mac[0], pcal->mac[1], pcal->mac[2], pcal->mac[3],
		pcal->mac[0], pcal->mac[1], pcal->mac[2], pcal->mac[3]);
#endif    
	}
	else {
		printf("*** not enough input arguments ...\n");
	}
}


/* [CPU 부하율] 명령 실행 시 측정창(500ms) 동안 idle 증분을 직접 재어 그 순간 부하율 산출.
 *  부하율 = 100 - (측정 idle/s ÷ 무부하최대 idle/s ×100). g_idleMax=관측 최대(0% 부하 기준).
 *  태스크별 호출누적(wdtTbl[Tid].count)도 함께 출력(상대 활동량 파악용). */
static void cmd_cpu(char *par) {
	extern volatile uint32_t g_idleCnt;
	extern uint32_t g_idleMax, g_idlePerSec;
	static const char *tn[] = {			/* Tid_ 인덱스(meter.h)와 매핑 */
		"-","Shell","FFT","Wave","Rmslog*","Metering","Energy*","Meter0",
		"Meter1","FS","Trend*","IOM","SMB","CmdProc","LED","GW","Meter2" };
	uint32_t i0, i1, meas, load, win = 500;	/* 측정창 ms */
	int i;
	WDT_DATA *wt = meter[0].cntl.wdtTbl;

	i0 = g_idleCnt;
	osDelayTask(win);					/* 측정창 동안 idle 누적 */
	i1 = g_idleCnt;
	meas = (i1 - i0) * (1000 / win);	/* idle/s 환산 */
	load = (g_idleMax > 0 && meas <= g_idleMax) ? (100u - (meas * 100u / g_idleMax)) : 0u;

	printf("[CPU] load=%u%% (measured idle/s=%u, calib max idle/s=%u, 1s-snap idle/s=%u)\n",
	       (unsigned)load, (unsigned)meas, (unsigned)g_idleMax, (unsigned)g_idlePerSec);
	printf("  task 호출누적(wdtTbl.count) — 상대 활동량:\n");
	for (i = 1; i <= 16; i++) {
		if (wt[i].enable || wt[i].count)
			printf("   %2d %-9s cnt=%u en=%u err=%u\n",
			       i, tn[i], (unsigned)wt[i].count, wt[i].enable, wt[i].errCnt);
	}
}

static void cmd_thd(char *par) {			/* THD 진단: online·U(RMS)·THD·wbFFT8k(fr/re)로 어디서 끊기는지 확인 */
	int i;
	extern WAVE_8K_BUF wbFFT8k[];
	for (i=0; i<ACTIVE_METER_CH_COUNT; i++) {
		METERING *m = &meter[i].meter;
		HARMONICS *h = &meter[i].hd;
		printf("M%d F=%.2f on=%d U=%.1f/%.1f/%.1f THD_U=%.2f/%.2f/%.2f fr=%d re=%d | Uh2=%.2f h50=%.2f\n",
			i, m->Freq, meter[i].cntl.online, m->U[0], m->U[1], m->U[2],
			m->THD_U[0], m->THD_U[1], m->THD_U[2],
			wbFFT8k[i].fr, wbFFT8k[i].re, h->U[0][2]/100.0, h->U[0][50]/100.0);
	}
}

static void cmd_fftTest(char *par) {			/* FFTTEST [50|60]: Goertzel vs CZT 대조·시간(기본 60) */
	char *p, *next;
	extern void fft_goertzel_test(int freq);
	int freq = 60;

	p = get_entry (par, &next);
	if (p != NULL && atoi(p) == 50) freq = 50;
	fft_goertzel_test(freq);
}

static void cmd_hwModel(char *par) {
	char *p, *next;

	p = get_entry (par, &next);
	if (p != NULL) {
		pcal->hwModel = (uint16_t)atoi(p);		/* 0=3CH, 1=2CH (추후 HV/Rogowski 등 확장) */
		storeHwSettings(pcal);					/* METER_CAL(FRAM)에 저장 */
		printf("HwModel = %d (%s) saved\n", pcal->hwModel, (pcal->hwModel == 1) ? "2CH" : "3CH");
	}
	else {
		printf("HwModel = %d (%s)\n", pcal->hwModel, (pcal->hwModel == 1) ? "2CH" : "3CH");
	}
}

static void cmd_debug(char *par) {
  char *p, *next;
	p = get_entry (par, &next);

  if (p != NULL) {
      ntDebugLevel = atoi(p);
		  printf("ntDebugLevel = %d\n",ntDebugLevel );
    
  }
	else {
		  printf("*** not enough input arguments ...\n");
	}
}

// static void cmd_gwEnable(char *par) {
// 	char *p, *next;

// 	p = get_entry (par, &next);
// 	if (p != NULL) {
// 		sscanf(p, "%d", &pdb->comm.gwEable);
// 		printf("gwEnable = %d\n", pdb->comm.gwEable);
    
//     if(pdb->comm.gwEable)
//       pdb->comm.RS485MasterMode = 2;    // gateway
// 		saveSettings(pdb);
//   	saveSettings2(pdb2);
    
// 	}
// 	else {
// 		printf("*** not enough input arguments ...\n");
// 	}
// }


static void cmd_hwVersion(char *par) {
	char *p, *next;

	p = get_entry (par, &next);
	if (p != NULL) {
		{ int _v=0; sscanf(p, "%d", &_v); pcal->hwVer = _v; }  /* hwVer U16 */
		printf("HwVersion = %d\n", pcal->hwVer);
		storeHwSettings(pcal);
	}
	else {
		printf("*** not enough input arguments ...\n");
	}	
}

static void cmd_devInfo(char *par) {
	printf("FW VERSION = %02x.%02x\n", pInfo->fwVer >> 8, pInfo->fwVer & 0xff);
	printf("HW MODE    = %d\n", 0);/*hwModel 미사용*/
	printf("HW VERSION = %d\n", pcal->hwVer);
	printf("HW MACress = %d:%d:%d:%d (%02x:%02x:%02x:%02x)\n", 
			pcal->mac[0], pcal->mac[1], pcal->mac[2], pcal->mac[3],
			pcal->mac[0], pcal->mac[1], pcal->mac[2], pcal->mac[3]);
}


void cmd_meter(char *par) {
	printf("U : %.3f, %.3f, %.3f\n", pmeter->U[0], pmeter->U[1], pmeter->U[2]);
	printf("I : %.3f, %.3f, %.3f\n", pmeter->I[0], pmeter->I[1], pmeter->I[2]);
}

/* [26/11/16] ADE9000 SPI 읽기 CRC 통계 출력 */
extern void spiCrcReport(int force);
void cmd_spicrc(char *par) {
	spiCrcReport(1);
}

/* [26/11/17] 이더넷 수신 누락 프레임 조회(meter.c ethDiagSample 누적) */
extern void ethDiagReport(void);
void cmd_eth(char *par) {
	ethDiagReport();
}

void cmd_saveenergy(char *par) {
	//ENERGY_NVRAM *pEgyNvr = &egyNvr;

	storeEnergy();
	printf("[[[Save Energy Data ...]]]\n");
}


void cmd_savecal(char *par) {
	storeHwSettings(pcal);
	printf("[[[Save HW Info & Cal. Data ...]]]\n");
}

/* [FW UPDATE] FTP로 업로드된 usrApp.bin 검증 — 부트로더(SV300_boot) 검증 미러.
   APP_SIGN(0x5a5a5a5a)이 워드7(바이트28)에 있어야 유효 이미지(부트로더도 progbuf[7]==APP_SIGN 확인).
   반환: 0=정상, -1=파일없음/FS미마운트, -2=크기이상, -3=읽기실패(너무 작음), -4=서명불량. *psize=바이트크기.
   ※경로 "\\usrApp.bin"=기본드라이브 루트 — FTP가 쓰는 경로('/'→'\')이자 3CH는 SPI NOR 유일드라이브라
     부트로더 S0:usrApp.bin과 동일 파일. (SD 병행 모델이면 경로 재확인 필요) */
int fwCheckUsrApp(uint32_t *psize) {
	FILE *fp;
	uint32_t hdr[8];
	FINFO fi;
	if (!s_fsMounted) return -1;
	fi.fileID = 0;
	if (ffind("usrApp.bin", &fi) != 0) return -1;					/* 파일 없음 */
	if (fi.size < 1024 || fi.size > (1024UL * 1024UL)) return -2;	/* 크기 이상(앱영역 1MB 상한) */
	fp = fopen("\\usrApp.bin", "rb");
	if (fp == NULL) return -1;
	if (fread(hdr, 1, sizeof(hdr), fp) != sizeof(hdr)) { fclose(fp); return -3; }	/* 헤더 읽기 실패 */
	fclose(fp);
	if (hdr[7] != 0x5a5a5a5aUL) return -4;							/* APP_SIGN 불량 */
	if (psize) *psize = fi.size;
	return 0;
}

/* [FW UPDATE] 브라우저 업로드된 .bin을 usrApp.bin으로 스트리밍 저장(FS 로직 분리 — web.c는 FILE 미사용).
   web.c apiFwUpload가 httpReadStream 청크를 받아 fwWrite로 전달. fh=void*(내부 FILE*). */
void *fwBeginWrite(void) {
	FILE *fp;
	fsFileLock();
	fp = fopen("\\usrApp.bin", "wb");
	if (fp != NULL) fsOpenHold(1);		/* [26/12/02] 업로드 중 조각 모음 보류 */
	fsFileUnlock();
	return (void *)fp;
}
int fwWrite(void *fh, const void *buf, int len) {
	if (fh == NULL) return -1;
	return (int)fwrite(buf, 1, (unsigned)len, (FILE *)fh);
}
void fwEndWrite(void *fh, int ok) {
	fsFileLock();
	if (fh) { fclose((FILE *)fh); fsOpenHold(-1); }
	if (!ok) fdelete("\\usrApp.bin");	/* 실패/미완 업로드 → 부분파일 삭제(부트로더 오굽기 방지) */
	fsFileUnlock();
}

/* [26/11/19] 웹 사이드바 로고(LOGO_FILE) — 8바이트 헤더(magic 'LOGO', ver) + 이미지.
   web.c 가 HTTP 청크 단위로 호출하며, 각 호출이 fsFileLock 을 짧게만 잡는다(네트워크 대기 중 잠금 없음). */
#define LOGO_MAGIC	0x4F474F4CUL	/* "LOGO" (LE) */
void *logoOpenRead(uint32_t *pver) {
	FILE *fp;
	uint32_t hdr[2] = {0, 0};
	fsFileLock();
	fp = fopen(LOGO_FILE, "rb");
	if (fp != NULL && (fread(hdr, 1, sizeof(hdr), fp) != sizeof(hdr) || hdr[0] != LOGO_MAGIC)) {
		fclose(fp);
		fp = NULL;
	}
	if (fp != NULL) fsOpenHold(1);		/* [26/12/02] 전송 중 조각 모음 보류 */
	fsFileUnlock();
	if (fp != NULL && pver) *pver = hdr[1];
	return (void *)fp;
}
int logoRead(void *fh, void *buf, int len) {
	int n;
	if (fh == NULL) return -1;
	fsFileLock();
	n = (int)fread(buf, 1, (unsigned)len, (FILE *)fh);
	fsFileUnlock();
	return n;
}
void logoClose(void *fh) {
	if (fh == NULL) return;
	fsFileLock();
	fclose((FILE *)fh);
	fsOpenHold(-1);
	fsFileUnlock();
}
void *logoBeginWrite(uint32_t ver) {
	FILE *fp;
	uint32_t hdr[2];
	hdr[0] = LOGO_MAGIC;
	hdr[1] = ver;
	fsFileLock();
	fp = fopen(LOGO_FILE, "wb");
	if (fp != NULL && fwrite(hdr, 1, sizeof(hdr), fp) != sizeof(hdr)) {
		fclose(fp);
		fdelete(LOGO_FILE);
		fp = NULL;
	}
	if (fp != NULL) fsOpenHold(1);		/* [26/12/02] 업로드 중 조각 모음 보류 */
	fsFileUnlock();
	return (void *)fp;
}
int logoWrite(void *fh, const void *buf, int len) {
	int n;
	if (fh == NULL) return -1;
	fsFileLock();
	n = (int)fwrite(buf, 1, (unsigned)len, (FILE *)fh);
	fsFileUnlock();
	return n;
}
void logoEndWrite(void *fh, int ok) {
	fsFileLock();
	if (fh) { fclose((FILE *)fh); fsOpenHold(-1); }
	if (!ok) fdelete(LOGO_FILE);
	fsFileUnlock();
}
void logoDelete(void) {
	fsFileLock();
	fdelete(LOGO_FILE);
	fsFileUnlock();
}

/*----------------------------------------------------------------------------
 * [26/12/02] NOR 파일시스템 유지관리 — 조각화로 꽉 차는 문제 대책
 *  실기(26/12/02): 16MB NOR 에 파일 합계 1.9MB 뿐인데 "0 bytes free" → egy15·수요·PQ 주간 파일 생성 실패·유실.
 *  원인: RL-FlashFS EFS 는 64KB 블록 안의 데이터가 모두 지워져야 그 블록을 회수한다. 자주 다시 쓰는 작은 파일
 *   (egy15·수요·알람 상태 등)과 10분마다 덧붙이는 PQ 파일(pq_ql)이 같은 블록에 섞여 어느 블록도 회수되지 않음.
 *   공간이 없으면 fopen("wb") 가 옛 파일만 지우고 새 파일을 못 만들어 파일이 사라졌다.
 *  대책
 *   B. fsSafeOpen/fsSafeClose — 임시 파일(path+"_t")에 다 쓴 뒤에만 옛 파일을 지우고 이름을 바꾼다(공간 없으면 옛 파일 유지).
 *      끊긴 경우: 임시 파일 쓰는 중 → 옛 파일 그대로, 옛 파일 삭제 후 이름 바꾸기 전 → fsSafeOpenRead 가 임시 파일을 복구.
 *   D. FS_CHECK_PERIOD 마다 남은 공간 확인, 기준 미만이면 경고 출력.
 *   A. 남은 공간 < FS_DEFRAG_FREE_KB 이면 현지 FS_DEFRAG_HOUR 시대에 하루 1회 fdefrag,
 *      < FS_CRIT_FREE_KB 이면 시각과 무관하게 즉시(최소 간격 FS_DEFRAG_MIN_GAP). 콘솔 DEFRAG = 즉시 실행(시간 측정용).
 *      조각 모음은 한 번의 긴 호출이라 그동안 FS_task 를 LLOW 로 내려 같은 LOW(IOM·웹·FTP)가 돌게 하고,
 *      FS·Shell·IOM 감시를 잠시 끈다(소요 시간 미측정 — 감시 초과 리셋으로 조각 모음이 중간에 끊기지 않게).
 *      FTP·FW 업로드·로고처럼 파일을 열어 둔 핸들이 있으면(fsOpenHold) 보류한다.
 *---------------------------------------------------------------------------*/
#define FS_TMP_SUFFIX		"_t"				/* 임시 파일 = 원래 이름 + "_t" ('_' 는 NOR 파일명에 이미 쓰는 문자) */
#define FS_CHECK_PERIOD		3600UL				/* 남은 공간 확인 주기(초) */
#define FS_DEFRAG_FREE_KB	4096UL				/* 4MB(16MB 의 25%) 미만 → 새벽 조각 모음 */
#define FS_CRIT_FREE_KB		1024UL				/* 1MB 미만 → 즉시 조각 모음 */
#define FS_DEFRAG_HOUR		3					/* 현지 03시대 */
#define FS_DEFRAG_MIN_GAP	(6UL * 3600UL)		/* 즉시 조각 모음 최소 간격(초) */

#ifdef USE_CMSIS_RTOS2
#define FS_DEL(p)	fdelete((p), NULL)
#else
#define FS_DEL(p)	fdelete(p)
#endif

static volatile int s_fsOpenHold;		/* 오래 열어 둔 핸들 수 */
static volatile uint8_t s_defragReq;	/* 콘솔 DEFRAG 요청 */
static uint32_t s_fsLastCheck;			/* 마지막 공간 확인(sysTick1s) */
static uint32_t s_lastDefrag;			/* 마지막 조각 모음(sysTick1s), 0 = 없음 */
static int s_defragMday = -1;			/* 새벽 조각 모음을 한 날(tm_mday) */
static FS_MAINT_INFO s_fsInfo;			/* 웹 표시용 마지막 점검·조각 모음 결과(웹은 FS 에 접근하지 않고 이 값만 읽음) */

void fsMaintGetInfo(FS_MAINT_INFO *p)
{
	__disable_irq();
	*p = s_fsInfo;
	__enable_irq();
}

static int fsTmpPath(char *dst, size_t n, const char *path)
{
	size_t l = strlen(path);
	if (l + sizeof(FS_TMP_SUFFIX) > n)
		return -1;
	memcpy(dst, path, l);
	memcpy(dst + l, FS_TMP_SUFFIX, sizeof(FS_TMP_SUFFIX));
	return 0;
}

/* frename 의 새 이름은 경로 없이 이름만 — NOR(플랫)은 path 전체, FAT 는 마지막 '\' 뒤 */
static const char *fsBaseName(const char *path)
{
	const char *p = strrchr(path, '\\');
	return (p != NULL) ? p + 1 : path;
}

FILE *fsSafeOpen(const char *path)
{
	char tmp[80];
	if (fsTmpPath(tmp, sizeof(tmp), path) < 0)
		return NULL;
	FS_DEL(tmp);		/* 지난번에 끊긴 임시 파일 */
	return fopen(tmp, "wb");
}

/* ok = 호출자의 fwrite 가 모두 성공했는지. 반환 0 = 교체 완료, -1 = 실패(옛 파일 유지 또는 임시 파일 남음) */
int fsSafeClose(const char *path, FILE *fp, int ok)
{
	char tmp[80];

	if (fp == NULL)
		return -1;
	if (fclose(fp) != 0)
		ok = 0;
	if (fsTmpPath(tmp, sizeof(tmp), path) < 0)
		return -1;
	if (!ok) {
		FS_DEL(tmp);
		printf("[FS] write FAIL %s (old file kept)\n", path);
		return -1;
	}
	FS_DEL(path);
	if (frename(tmp, fsBaseName(path)) != 0) {
		printf("[FS] rename FAIL %s -> %s (recovered on next load)\n", tmp, path);
		return -1;
	}
	return 0;
}

/* 원본이 없고 임시 파일만 있으면(옛 파일 삭제 후 이름 바꾸기 전에 끊김) 임시 파일을 원본으로 되살린 뒤 연다 */
FILE *fsSafeOpenRead(const char *path)
{
	char tmp[80];
	FILE *fp = fopen(path, "rb");

	if (fp != NULL || fsTmpPath(tmp, sizeof(tmp), path) < 0)
		return fp;
	fp = fopen(tmp, "rb");
	if (fp == NULL)
		return NULL;
	fclose(fp);
	if (frename(tmp, fsBaseName(path)) != 0)
		return NULL;
	printf("[FS] recovered %s from %s\n", path, tmp);
	return fopen(path, "rb");
}

void fsOpenHold(int delta)
{
	__disable_irq();
	s_fsOpenHold += delta;
	if (s_fsOpenHold < 0)
		s_fsOpenHold = 0;
	__enable_irq();
}

static uint32_t fsFreeKB(void)
{
	return (uint32_t)(ffree("") >> 10);
}

/* 감시 잠시 끄기/되돌리기 — 되돌릴 때 카운트를 채워 바로 감시 초과로 잡히지 않게 */
static void fsWdtPause(const int *ids, int n, uint8_t *saved)
{
	int i;
	for (i = 0; i < n; i++) {
		saved[i] = pcntl->wdtTbl[ids[i]].enable;
		pcntl->wdtTbl[ids[i]].enable = 0;
	}
}

static void fsWdtResume(const int *ids, int n, const uint8_t *saved)
{
	int i;
	for (i = 0; i < n; i++) {
		pcntl->wdtTbl[ids[i]].count = 1;
		pcntl->wdtTbl[ids[i]].errCnt = 0;
		pcntl->wdtTbl[ids[i]].enable = saved[i];
	}
}

/* 반환 1 = 실행함, 0 = 열린 파일 때문에 보류 */
static int fsDefragRun(const char *why)
{
	static const int ids[] = { Tid_Fs, Tid_Shell, Tid_Iom };
	uint8_t saved[3];
	uint32_t kb0, kb1;
	uint64_t t0;
	int rc;

	fsFileLock();
	if (s_fsOpenHold > 0) {
		fsFileUnlock();
		s_fsInfo.postponed++;
		printf("[FS] defrag postponed (%s): %d file(s) open (FTP/upload/logo)\n", why, s_fsOpenHold);
		return 0;
	}
	kb0 = fsFreeKB();
	printf("[FS] defrag start (%s), free %uKB — FS/console paused until done\n", why, (unsigned)kb0);
	fsWdtPause(ids, 3, saved);
	os_tsk_prio_self(OS_TASK_PRIORITY_LLOW);	/* 같은 LOW(IOM·웹·FTP)가 돌 수 있게 */
	t0 = sysTick64;
	rc = fdefrag("");
	os_tsk_prio_self(OS_TASK_PRIORITY_LOW);		/* FS_task 원래 우선순위(app_main.c) */
	fsWdtResume(ids, 3, saved);
	kb1 = fsFreeKB();
	fsFileUnlock();
	s_lastDefrag = sysTick1s;
	s_fsInfo.defragTs  = sysTick1s;
	s_fsInfo.defragRc  = rc;
	s_fsInfo.defragMs  = (uint32_t)(sysTick64 - t0);
	s_fsInfo.defragKb0 = kb0;
	s_fsInfo.defragKb1 = kb1;
	s_fsInfo.defragCnt++;
	s_fsInfo.freeKB    = kb1;
	s_fsInfo.checkTs   = sysTick1s;
	printf("[FS] defrag %s rc=%d %ums, free %uKB -> %uKB\n",
	       (rc == 0) ? "ok" : "FAIL", rc, (unsigned)(sysTick64 - t0), (unsigned)kb0, (unsigned)kb1);
	return 1;
}

/* FS_task 루프(100ms)에서 호출 */
void fsMaintTick(void)
{
	uint32_t now = sysTick1s, kb;

	if (s_defragReq) {
		s_defragReq = 0;
		fsDefragRun("console");
		return;
	}
	if (s_fsLastCheck != 0 && (now - s_fsLastCheck) < FS_CHECK_PERIOD)
		return;
	s_fsLastCheck = now;

	fsFileLock();
	kb = fsFreeKB();
	fsFileUnlock();
	s_fsInfo.freeKB  = kb;
	s_fsInfo.checkTs = now;
	s_fsInfo.valid   = 1;
	if (kb >= FS_DEFRAG_FREE_KB)
		return;

	if (kb < FS_CRIT_FREE_KB) {
		printf("[FS] ★free %uKB < %uKB\n", (unsigned)kb, (unsigned)FS_CRIT_FREE_KB);
		if (s_lastDefrag == 0 || (now - s_lastDefrag) >= FS_DEFRAG_MIN_GAP)
			fsDefragRun("critical");
		return;
	}
	printf("[FS] free %uKB < %uKB — defrag at %02d:xx\n", (unsigned)kb, (unsigned)FS_DEFRAG_FREE_KB, FS_DEFRAG_HOUR);
	if (pcntl->tod.tm_hour == FS_DEFRAG_HOUR && pcntl->tod.tm_mday != s_defragMday) {
		if (fsDefragRun("daily"))
			s_defragMday = pcntl->tod.tm_mday;
	}
}

/* 콘솔 DEFRAG — FS_task 가 다음 루프에서 실행(파일 잠금·감시 처리를 한곳에서) */
static void cmd_defrag(char *par) {
	(void)par;
	s_defragReq = 1;
	printf("defrag requested — runs in FS_task, watch for \"[FS] defrag\" lines\n");
}

static void cmd_reboot(char *par) {
	reqReboot(0x1234);	// smb_rtu.c에 선언
}

static void cmd_initdb(char *par) {
	pcntl->factReset = 0x1234;
}


/* ADCH <ch> <1=CS-LOW/0=CS-HIGH>
 * ADE9000 Chip Select 핀을 수동으로 직접 제어한다.
 * ch: 0=M0(SSP0), 1=M1(SSP1), 2=M2(SSP1)
 * 1=SELECT(LOW), 0=DESELECT(HIGH) */
static void cmd_adch(char *par)
{
	char *p, *next;
	int ch, state;

	p = get_entry(par, &next);
	if (p == NULL) {
		printf("Usage: ADCH <ch> <1=SELECT/0=DESELECT>\n");
		printf("  ch   : 0=M0(SSP0)  1=M1(SSP1)  2=M2(SSP1)\n");
		printf("  state: 1=CS LOW(선택)  0=CS HIGH(해제)\n");
		return;
	}
	ch = atoi(p);

	p = get_entry(next, &next);
	if (p == NULL) {
		printf("Usage: ADCH <ch> <1=SELECT/0=DESELECT>\n");
		return;
	}
	state = atoi(p);

	if (ch < 0 || ch >= METER_CH_COUNT) {
		printf("[ADCH] Error: ch=%d, valid range 0~%d\n", ch, METER_CH_COUNT - 1);
		return;
	}

	if (state) {
		selectMeter(ch);
		printf("[ADCH] M%d CS --> LOW  (Selected)\n", ch);
	} else {
		deSelectMeter(ch);
		printf("[ADCH] M%d CS --> HIGH (Deselected)\n", ch);
	}
}

/* ADST [ch]
 * ADE9000 채널별 SPI 통신 상태(chipId/version/fail/retry)를 출력한다.
 * ch 생략 시 전체 채널 출력. */
static void cmd_adst(char *par)
{
	char *p, *next;
	int i, start = 0, end = METER_CH_COUNT - 1;
	const ADE_STATUS *st;

	p = get_entry(par, &next);
	if (p != NULL) {
		int ch = atoi(p);
		if (ch < 0 || ch >= METER_CH_COUNT) {
			printf("[ADST] Error: ch=%d, valid range 0~%d\n", ch, METER_CH_COUNT - 1);
			return;
		}
		start = end = ch;
	}

	printf("=== ADE9000 Status ===\n");
	for (i = start; i <= end; i++) {
		st = getAdeStatus(i);
		printf("[M%d] %s | chipId=0x%08x | version=0x%04x | fail=%d | retry=%d\n",
		       i,
		       st->online ? "ONLINE " : "OFFLINE",
		       st->chipId, st->version,
		       st->failCount, st->retryCount);
	}
}

static int tdebug;
uint8_t mdebug;

void tdebug_on(void)
{
 	//tdebug = 1;
 	mdebug=1;
}

void tdebug_off(void)
{
 	tdebug = 0;
 	mdebug = 0;
 }


// static void cmd_iodb(char *par) {
//   pcntl->ioDbFlag = 0x1234;
// }

// static void cmd_doOn(char *par) {
//  char *p, *next;
//  int  pnt=0;
// 	p = get_entry (par, &next);

//   if (p != NULL) {
//       pnt = atoi(p);
// 		  printf("pnt = %d\n",pnt );
    
//   }
// 	else {
// 		  printf("*** not enough input arguments ...\n");
// 	}
//   sendIOCommand(pnt,1);
// }

// static void cmd_doOff(char *par) {
//  char *p, *next;
//  int  pnt=0;
// 	p = get_entry (par, &next);

//   if (p != NULL) {
//       pnt = atoi(p);
// 		  printf("pnt = %d\n",pnt);
    
//   }
// 	else {
// 		  printf("*** not enough input arguments ...\n");
// 	}
//   sendIOCommand(pnt,0);
// }


static void cmd_blup(char *par) {
#if LCD_CONFG
	LcdBackLightUpDown(10);
#endif
}

static void cmd_bldown(char *par) {
#if LCD_CONFG	
	LcdBackLightUpDown(-10);
#endif
}

static void cmd_TrVTrg(char *par) {
	pcntl->TrVTrg = 1;
}

static void cmd_TrCTrg(char *par) {
	pcntl->TrCTrg = 1;
}

static void cmd_ethrst(char *par) {
	Chip_GPIO_SetPinOutLow (LPC_GPIO_PORT, 4, 12);
	osDelayTask(10);
	Chip_GPIO_SetPinOutHigh (LPC_GPIO_PORT, 4, 12);
	printf("---> EthRST ...\n");
}
//
//
//

void init_card (void) {
#ifdef HWV1
  /* RL-FlashFS: SF0_DEF → 기본 드라이브 S: (SPIFI NOR, sf0_drv) */
  {
    U32 retv;

    if (s_fsMounted) {
      return;
    }

    retv = finit (NULL);
    /* 임베디드 NOR(SPIFI)은 카드처럼 "삽입 대기"가 없다. 새/blank 칩은 finit=1(미포맷)을
     *  반환하므로 finit!=0 이면 한 번 포맷 시도 (retv==1 제외하면 새 칩이 영영 포맷 안 됨) */
    if (retv != 0) {
      printf ("\nSPI Flash: finit=%u, try FORMAT\n", (unsigned)retv);
      strcpy (&in_line[0], "KEIL\r\n");
      cmd_format (&in_line[0]);
      retv = finit (NULL);
    }
    if (retv != 0) {
      printf ("\nSPI Flash FS finit failed (%u)\n", (unsigned)retv);
    } else {
      s_fsMounted = 1;
    }
  }
#else
  U32 retv;

  if (s_fsMounted) {
    return;
  }

  while ((retv = finit (NULL)) != 0) {        /* Wait until the Card is ready */
    if (retv == 1) {
      printf ("\nSD/MMC Init Failed");
      printf ("\nInsert Memory card and press key...\n");
    }
    else {
      printf ("\nSD/MMC Card is Unformatted");
      strcpy (&in_line[0], "KEIL\r\n");
      cmd_format (&in_line[0]);
    }
  }
  if (retv == 0) {
    s_fsMounted = 1;
  }
#endif
	
#ifdef USE_FREERTOS	// FreeRTOS에서 finit() 호출 후 SystemCoreClock 값이 0 으로 변경된다.
	SystemCoreClockUpdate();
#endif
}

void ls() {
   cmd_dir(NULL);
}

typedef struct scmd {
  char val[10];
  void (*func)(char *par);
} SCMD;


static const SCMD cmd[] = {
  "CAP",    cmd_capture,
  "TYPE",   cmd_type,
  "REN",    cmd_rename,
  "COPY",   cmd_copy,
  "DEL",    cmd_delete,
  "DIR",    cmd_dir,
  "DEFRAG", cmd_defrag,		/* [26/12/02] NOR 조각 모음 즉시 실행(소요 시간·회수 공간 출력) */
  "FORMAT", cmd_format,
  "HELP",   cmd_help,
  "FILL",   cmd_fill,
  "?",      cmd_help,
	"METER",	cmd_meter,
	"VG",	cmd_vgain,
	"IG", cmd_igain,
	"PH", cmd_phgain,
	"WG", cmd_wgain,
	"INDIAG", cmd_indiag,		/* In(ZCT) 계측 경로 진단 */
	"SNMPCFG", cmd_snmpcfg,		/* SNMP 설정(비밀번호 포함) 확인 */
	"CLRVG", cmd_clrvgain,
	"CLRIG", cmd_clrigain,
	"CLRPH", cmd_clrph,
	"CLRWG", cmd_clrwg,
	"SAVECAL", cmd_savecal,
	"SAVEENG", cmd_saveenergy,
	"SPICRC", cmd_spicrc,
	"ETH", cmd_eth,
	"CLROS", cmd_clrdcos,
	"DCOS",  cmd_dcos,
	"TIME", cmd_datetime,
	"INITQUAL", cmd_initQual,
	"SNSET", cmd_macset,
	"MODEL", cmd_hwModel,
//	"HWMODEL", cmd_hwModel,
	"FFTTEST", cmd_fftTest,			/* Goertzel vs CZT 고조파/시간 대조(검증) */
	"THD", cmd_thd,				/* THD/전압고조파 즉시출력(태스크 단계시험용) */
	"CPU", cmd_cpu,				/* CPU 부하율 측정(500ms 창) + 태스크별 호출누적 */
	"HWVER", cmd_hwVersion,
//	"GWENABLE", cmd_gwEnable,
	"DEVINFO", cmd_devInfo,
	"INITDB", cmd_initdb,
  "REBOOT", cmd_reboot,
	"BL+", cmd_blup,
	"BL-", cmd_bldown,
	"ETHRST", cmd_ethrst,
	"TRVTRG", cmd_TrVTrg,
	"TRCTRG", cmd_TrCTrg,
	"FDON", tdebug_on,
	"FDOFF", tdebug_off,
	"DEBUG", cmd_debug,
	"ADCH", cmd_adch,
	"ADST", cmd_adst,

//	"FLOWSET", cmd_flowset,
  // "VTHDSET", cmd_v_thdoffset, 
  // "ITHDSET", cmd_i_thdoffset, 
//"IODB", cmd_iodb,
//"DOON", cmd_doOn,
//"DOOFF", cmd_doOff,

#ifdef	FTP_WAVE
	"FTPC", cmd_ftpc
#endif

};

#define CMD_COUNT   (sizeof (cmd) / sizeof (cmd[0]))

void init_directory() {
	FILE *fp;
	uint32_t init=0;
	char path[64];
	
	/* FS 미마운트(finit 실패) 시 fopen이 NULL → fclose(NULL)로 HardFault 나므로 진입 차단 */
	if (!s_fsMounted) {
		printf("{{FS not mounted - skip directory init}}\n");
		return;
	}

	/* [26/12/02] 펌웨어 업데이트 파일 정리 — 부트로더(SV300_boot boot.c)는 부팅마다 S0:usrApp.bin 을 읽어
	 *  서명(APP_SIGN)만 보고 내부 플래시와 다르면 다시 굽는다(전체 CRC 없음). 파일이 남아 있으면
	 *  ① 나중에 NOR 에서 내용이 깨질 때 깨진 이미지를 굽고 ② ULINK 로 올린 앱을 옛 버전으로 되돌린다.
	 *  앱이 여기까지 왔다 = 부트로더가 굽기·확인(Compare OK / write & verify OK)을 마쳤다 → 지워도 잃는 것 없음.
	 *  (GEMS3520 todo 2.1 과 같은 대응) */
	if (fdelete("\\usrApp.bin") == 0)
		printf("[FW] usrApp.bin deleted (already applied by bootloader)\n");

	sprintf(path, "init.ini");
	fp = fopen(path, "rb");
	if (fp == NULL) {
		printf("{{Can't open Init File(%s)}}\n", path);

		fp = fopen(CONCAT(SYS_DIR, TEMP_FILE), "wb");
		if (fp) fclose(fp);
		printf("[[Create Directory(%s)]]\n", CONCAT(SYS_DIR, TEMP_FILE));

		fp = fopen(CONCAT(LOG_PQ_DIR, TEMP_FILE), "wb");
		if (fp) fclose(fp);
		printf("[[Create Directory(%s)]]\n", CONCAT(LOG_PQ_DIR, TEMP_FILE));

		fp = fopen(CONCAT(LOG_TREND_DIR, TEMP_FILE), "wb");
		if (fp) fclose(fp);
		printf("[[Create Directory(%s)]]\n", CONCAT(LOG_TREND_DIR, TEMP_FILE));

		fp = fopen(CONCAT(TRG_PQ_DIR, TEMP_FILE), "wb");
		if (fp) fclose(fp);
		printf("[[Create Directory(%s)]]\n", CONCAT(TRG_PQ_DIR, TEMP_FILE));

		fp = fopen(CONCAT(TRG_TRANSIENT_DIR, TEMP_FILE), "wb");
		if (fp) fclose(fp);
		printf("[[Create Directory(%s)]]\n", CONCAT(TRG_TRANSIENT_DIR, TEMP_FILE));

		fp = fopen(CONCAT(FW_DIR, TEMP_FILE), "wb");
		if (fp) fclose(fp);
		printf("[[Create Directory(%s)]]\n", CONCAT(FW_DIR, TEMP_FILE));

		fp = fopen(CONCAT(ALARM_DIR, TEMP_FILE), "wb");
		if (fp) fclose(fp);
		printf("[[Create Directory(%s)]]\n", CONCAT(ALARM_DIR, TEMP_FILE));

		fp = fopen(CONCAT(EVENT_DIR, TEMP_FILE), "wb");
		if (fp) fclose(fp);
		printf("[[Create Directory(%s)]]\n", CONCAT(EVENT_DIR, TEMP_FILE));

		init=1;
		fp = fopen(F_INIT, "wb");
		if (fp) {
			fwrite(&init, sizeof(init), 1, fp);
			fclose(fp);
		}

		printf("[[Create System Directory, init=%d...]]\n", init);
	}
	else {
		fread(&init, sizeof(int), 1, fp);
		fclose(fp);

		printf("[[Init Mode = %d\n", init);
	}
}


void FS_Init() {
	char buf[] = "Hello World";
	FILE *fp;
	printf (intro);                               /* display example info       */
	printf (help);
	init_card ();	
	init_directory();

	// fp = fopen("test1.txt", "w");
	// fwrite(buf, sizeof(buf), 1, fp);
	// fclose(fp);
}


void shell (void) {
  static BOOL prompt = __TRUE;
  static char *sp,*cp,*next;
  static U32 i;

	//while (1) {
    if (prompt) {
      printf ("\nCmd> ");                       /* display prompt             */
      fflush (stdout);
    }
                                                /* get command line input     */
    if (getline (in_line, sizeof (in_line))) {
      sp = get_entry (&in_line[0], &next);
      if (*sp == 0) {
				prompt = __TRUE;
        return;
      }

      for (cp = sp; *cp && *cp != ' '; cp++) {
        *cp = toupper (*cp);                    /* command to upper-case      */
      }
      for (i = 0; i < CMD_COUNT; i++) {
        if (strcmp (sp, (const char *)&cmd[i].val)) {
          continue;
        }
        init_card();                            /* check if card is removed   */
        cmd[i].func (next);                     /* execute command function   */
        break;
      }
      if (i == CMD_COUNT) {
        printf ("\nCommand error\n");
      }
      prompt = __TRUE;
    }
    else {
			prompt = __FALSE;
		}
		
	//}
}

#endif   // FS