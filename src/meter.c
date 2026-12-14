#include "os_port.h"
#include "board.h"
#include "meter.h"
#include "stdio.h"
#include "ade9000.h"
#include "ssplib.h"
#include "math.h"
#include "fft.h"
#include "stdlib.h"
#include "string.h"
#include "time.h"
#include "crc.h"
#include "debug.h"
#include "alarm.h"
#include "snmp_trap.h"
#include "snmp_cfg.h"

#define	FW_VER	0006
#define	FW_BUILD_YEAR 26
#define	FW_BUILD_MON  12
#define	FW_BUILD_DAY  14

#define	SQRT_2	 1.414213562 

#ifdef CH3
METER_DEF	meter[3] __attribute__ ((section ("EXT_RAM"), zero_init));
#else
METER_DEF	meter[2] __attribute__ ((section ("EXT_RAM"), zero_init));
#endif
METER_CAL	meterCal __attribute__ ((section ("EXT_RAM"), zero_init));
SETTINGS	db __attribute__ ((section ("EXT_RAM"), zero_init));
#ifdef CH3
ADE9000_REG ade9000[3] __attribute__ ((section ("EXT_RAM"), zero_init));
#else
ADE9000_REG ade9000[2] __attribute__ ((section ("EXT_RAM"), zero_init));
#endif

/* 더블 버퍼: copySimpleMap()이 뒷버퍼를 채운 뒤 psmpMap을 원자적으로 교체.
 *  읽는 쪽(Modbus)은 항상 완결된 스냅샷만 봄 → float/에너지 torn read 방지. */
SMP_MAP		smpMapBuf[2] __attribute__ ((section ("EXT_RAM"), zero_init));
SMP_MAP		* volatile psmpMap=&smpMapBuf[0];

METER_CAL	*pcal=&meterCal;

SETTINGS	*pdb=&db;
SETTINGS	*pdbk=&meter[0].setting;
uint16_t	*pmset=METER_MB_SETTING_REGS(meter[0]);

METERING 	*pmeter=&meter[0].meter;
CNTL_DATA	*pcntl=&meter[0].cntl;
METER_INFO *pInfo=&meter[0].info;
IOM_DATA *piom=&meter[0].iom;

TIME_STAMP freezeTod;
IO_CFG	*piocfg=&meter[0].setting.iom;

WAVE_PGBUF	wQ[METER_CH_COUNT] __attribute__ ((section ("EXT_RAM"), zero_init));
WAVE_8K_BUF wbFFT8k[METER_CH_COUNT] __attribute__ ((section ("EXT_RAM"), zero_init)); 
WAVE_WINDOW_BLK wvblk[METER_CH_COUNT] __attribute__ ((section ("EXT_RAM"), zero_init)); 
WAVE_HF_CAP wbCap[METER_CH_COUNT] __attribute__ ((section ("EXT_RAM"), zero_init)); 
WAVE_LF_CAP wbCapLF[METER_CH_COUNT] __attribute__ ((section ("EXT_RAM"), zero_init)); 
RMS_CAP	rmsCap[METER_CH_COUNT] __attribute__ ((section ("EXT_RAM"), zero_init)); 
FAST_RMS_BUF rmsWin[METER_CH_COUNT] __attribute__ ((section ("EXT_RAM"), zero_init)); 
FFT_CZT fftMem  __attribute__ ((section ("EXT_RAM"), zero_init)); 

#ifdef	DAQ
DAQ_BUF	daq	__attribute__ ((section ("EXT_RAM"), zero_init)); 
#endif

FS_Q	fsQ;
FFT_CZT *pFFT = &fftMem;

extern OsTaskId  tid_fft;
ENERGY_NVRAM 	egyNvr;
EGY15_CH		egy15[METER_CH_COUNT];	/* 15분 슬롯 에너지 아카이브(METER_DEF 밖 별도 전역) */

extern void assertEventOutput(int, int);

int		saveLockEnergy=0;
static uint32_t egyLastSave = 0;	/* [에너지 저장 스로틀] 마지막 storeEnergy 시각(sysTick1s) */
static int      egyDirty = 0;		/* 전력량 변화 누적(미저장) 표시 */
#define EGY_SAVE_SEC 300			/* 변화 있으면 5분마다 1회 저장(월변경/클리어는 즉시) */
#define EGY_SAVE_RETRY_SEC 10		/* FRAM 기록 실패 시 재시도 간격 */
static uint32_t spiCrcRptTs;		/* SPI CRC 통계 주기 출력 시각 */
volatile uint8_t g_meterReady = 0;   /* 계측 M0~M(ACTIVE-1) Buffer Ready 완료 → 웹/Modbus 통신 게이트 */
volatile uint8_t g_wfbQuiet = 0;     /* [Quiet Capture] 1=조용창(파형 캡처중) → CPU 워커(RMSLog/PostScan/FFT/Dummy)는 양보. WV_QCAP */
volatile uint8_t g_sdBusy = 0;       /* [Quiet Capture] sticky: flash ProgramPage/EraseSector가 1로 세움(XIP정지·인터럽트지연으로 M0 교란). Wave_Task가 감시창마다 리셋→체크(활동 있으면 그 캡처 폐기·재시도). WV_QCAP */
static uint32_t mmLastSave = 0;      /* [FAT처닝수정] max/min flash 마지막 저장 시각(초) */
static int mmDirty = 0;              /* max/min RAM 갱신됨(새 극값) → 주기 저장 대기 */
#define MM_SAVE_SEC 900              /* max/min flash 저장 최소 간격(15분) — 노이즈 극값마다 파일 통째 재기록(FAT 처닝) 방지 */

static const void *fsMsgPayload(const FS_MSG *p)
{
	if (p == NULL)
		return NULL;
	if (p->useData)
		return p->data;
	return p->pbuf;
}

/* M0/M1/M2가 동시에 fopen/fwrite 하면 FatFS 내부 포인터가 깨질 수 있음 */
static OsMutex fsFileMutex;
static uint8_t fsFileMutexReady;

void fsFileLockInit(void)
{
	if (!fsFileMutexReady) {
		osCreateMutex(&fsFileMutex);
		fsFileMutexReady = 1;
	}
}


void fsFileLock(void)
{
	if (!fsFileMutexReady)
		fsFileLockInit();
	osAcquireMutex(&fsFileMutex);
}

void fsFileUnlock(void)
{
	osReleaseMutex(&fsFileMutex);
}

/* [26/11/16 진단 → 11/17 콘솔 조회로 전환] 이더넷 수신 누락 프레임(DMA_MFRM_BUFOF, 읽으면 클리어).
 *  [15:0]=수신 디스크립터 부족으로 버린 프레임, [27:17]=FIFO 넘침으로 버린 프레임.
 *  Metering_Task 가 100ms 마다 읽어 누적만 하고(카운터 넘침 방지), 자동 출력은 없다 — 콘솔 ETH 로 조회.
 *  사내망 브로드캐스트 폭주(11/16 실측 10~30초 간격, 100ms 당 최대 63) 같은 현장 네트워크 문제 판별용.
 *  bursts = 누락이 있던 100ms 횟수, max = 100ms 최대 누락 */
typedef struct {
	uint32_t desc, fifo, bursts, max;
} ETH_MISS;
static ETH_MISS ethTot, ethWin, ethPrev;	/* 부팅 후 누계 / 진행 중 60초 / 직전 60초 */
static uint32_t ethWinTs, ethLastTs;		/* 창 시작, 마지막 누락 시각(sysTick1s) */

void ethDiagSample(void)
{
	uint32_t mf = LPC_ETHERNET->DMA_MFRM_BUFOF;
	uint32_t nd = mf & DMA_MFRM_FMCMSK, nf = DMA_MFRM_FMA(mf);

	if (nd + nf) {
		ethTot.desc += nd;  ethWin.desc += nd;
		ethTot.fifo += nf;  ethWin.fifo += nf;
		ethTot.bursts++;    ethWin.bursts++;
		if (nd + nf > ethTot.max) ethTot.max = nd + nf;
		if (nd + nf > ethWin.max) ethWin.max = nd + nf;
		ethLastTs = sysTick1s;
	}
	if ((uint32_t)(sysTick1s - ethWinTs) >= 60) {
		ethPrev = ethWin;
		memset(&ethWin, 0, sizeof(ethWin));
		ethWinTs = sysTick1s;
	}
}

/* 콘솔 ETH — 부팅 후 누계·직전 60초·마지막 누락 시각 */
void ethDiagReport(void)
{
	printf("[ETH] rx missed since boot: desc=%u fifo=%u bursts=%u max=%u\n",
	       (unsigned)ethTot.desc, (unsigned)ethTot.fifo, (unsigned)ethTot.bursts, (unsigned)ethTot.max);
	printf("[ETH] rx missed last 60s : desc=%u fifo=%u bursts=%u max=%u\n",
	       (unsigned)ethPrev.desc, (unsigned)ethPrev.fifo, (unsigned)ethPrev.bursts, (unsigned)ethPrev.max);
	if (ethTot.bursts)
		printf("[ETH] last miss %u s ago\n", (unsigned)(sysTick1s - ethLastTs));
	else
		printf("[ETH] no rx miss since boot\n");
}

/* ffind()가 돌려준 이름(info.name)으로 fdelete/fopen용 전체 경로를 만든다.
 *  NOR 플랫(NOSDMEM): info.name 이 이미 "pq_ql_...d"처럼 접두어 포함 전체 파일명 → 그대로 사용.
 *  FAT: info.name 은 폴더 없는 순수 파일명 → dir + DIRSEP 를 앞에 붙인다.
 *  (26/11/04 이전엔 플랫에서도 접두어를 한 번 더 붙여 "pq_pq_ql_..." 삭제가 항상 실패했음) */
void fsPathFromFind(char *path, const char *dir, const char *name)
{
#ifdef NOSDMEM
	(void)dir;
	strcpy(path, name);
#else
	sprintf(path, "%s" DIRSEP "%s", dir, name);
#endif
}

int getTzOffset(int tz) {
	//if (tz > 31) tz = 0;
	//return tzTable[tz]*60;
	return tz*60;
}

void putFsQ(FS_MSG *p) {
	uint32_t primask;
	int next, tries = 0;
	FS_MSG copy;

	if (p == NULL)
		return;
	copy = *p;
	if (copy.size > 0 && copy.size <= FS_MSG_DATA_SZ && copy.pbuf != NULL) {
		memcpy(copy.data, copy.pbuf, copy.size);
		copy.useData = 1;
		copy.pbuf = NULL;
	}
	else if (copy.pbuf != NULL) {
		copy.useData = 0;	/* [버그수정] 인라인 불가한 큰 버퍼(RMS_CAP 28816B 등): pbuf 사용 강제.
					   호출자 스택의 미초기화 useData가 nonzero면 빈 data가 기록돼 파일이 0/garbage 되던 문제 */
	}

	for (;;) {
		primask = __get_PRIMASK();
		__disable_irq();
		next = fsQ.fr + 1;
		if (next >= FS_MSG_CNT)
			next = 0;
		if (next != fsQ.re)
			break;
		__set_PRIMASK(primask);
		if (++tries > 200)
			return;
		osDelayTask(5);
	}

	memcpy(&fsQ.mQ[fsQ.fr], &copy, sizeof(copy));
	fsQ.fr = next;
	__set_PRIMASK(primask);

#ifdef __FREERTOS	
   if (fsQ.tid != 0) 
      xTaskNotify(fsQ.tid, 0x1, eSetBits);
#else
	os_evt_set(0x1, fsQ.tid);
#endif	
}

uint16_t getFwVersion()
{
	return pInfo->fwVer;
}

uint8_t getHwVersion()
{
	return pInfo->hwVer;
}

uint8_t getHwModel()
{
	return (uint8_t)pcal->hwModel;		// 0=3CH, 1=2CH (확장 예정)
}
uint8_t getHwCh()
{
	return (pcal->hwModel == 1) ? 2 : 3;	// hwModel 1=2CH, 0=3CH
}

void setMeterInfo() {
	int i;
	
	pInfo->sn[0] = (pcal->sn[0] >> 8) & 0xff;
	pInfo->sn[1] = (pcal->sn[0]) & 0xff;
	pInfo->sn[2] = (pcal->sn[1] >> 24) & 0xff;
	pInfo->sn[3] = (pcal->sn[1] >> 16) & 0xff;
	pInfo->sn[4] = (pcal->sn[1] >> 8) & 0xff;
	pInfo->sn[5] = (pcal->sn[1]) & 0xff;
	
	pInfo->hwVer = pcal->hwVer;
	pInfo->hwModel = pcal->hwModel;		/* 7086 HW MODEL(260812): 0=3CH, 1=2CH */
	pInfo->fwVer = FW_VER;
	pInfo->fwBuildYear = FW_BUILD_YEAR;
	pInfo->fwBuildMon  = FW_BUILD_MON;
	pInfo->fwBuildDay  = FW_BUILD_DAY;
	
#if 1	// Chiip ID로 mac 주소 변경
	{
		uint32_t uid = Chip_IAP_ReadUID();
		pInfo->mac[0] = (uid >> 24) & 0xff;
		pInfo->mac[1] = (uid >> 16) & 0xff; 
		pInfo->mac[2] = (uid >> 8)  & 0xff; 
		pInfo->mac[3] = uid & 0xff;
	
		pInfo->mac_msb[0] = MAC_MSB0;
		pInfo->mac_msb[1] = MAC_MSB1;
	}
#else
	for (i=0; i<4; i++) {		
		pInfo->mac[i] = pcal->mac[i];
	}
#endif
	printf("  **********************************************\n\n");
	printf("  1.  Display SV300 Version \n");
    printf("  2.  Copyright NTEK System Co.Ltd\n");
    printf("  3.  Version        :  V%02X.%02X\n", FW_VER>>8&0xff, FW_VER&0xff);
    printf("  4.  Revision Date  :  %d/%02d/%02d\n", FW_BUILD_YEAR, FW_BUILD_MON, FW_BUILD_DAY);  
    printf("  **********************************************\n\n");	
#ifdef	GETTHD
    printf("  thd offset :  v[%.1f]/I[%.1f]\n", pcal->v_thd_offset, pcal->i_thd_offset);  
#endif 

}

uint32_t getThresHold(int type)
{
//	if(type==CT_RCT){
//		return (db[id].freq==0)?THR_VAL_RCT_60Hz:THR_VAL_RCT_50Hz;
//	}
//	else{
//		return _thrList[type];
//	}
	return 0;
}

/* 교정용 PT/CT 프리셋 — db 갱신 후 meter[0].setting 동기화·저장(build_set_db와 동일) */
static void set_cal_channel_pt_ct(int id, uint16_t wiring, int inorm, int ct1, int zctScale)
{
	db.pt[id].wiring = wiring;
	db.pt[id].vnorm = 220;
	db.pt[id].PT1 = 220;
	db.pt[id].PT2 = 220;
	db.ct[id].inorm = inorm;
	db.ct[id].CT1 = ct1;
	db.ct[id].CT2 = 1;
	db.ct[id].zctScale = zctScale;
	db.ct[id].zctType = 1;
}

static void commit_db_settings(void)
{
	memcpy(&meter[0].setting, &db, sizeof(SETTINGS));
	reqSaveSettings(0x1234);
}

static void apply_cal_preset_all_ch(uint16_t wiring, int inorm, int ct1, int zctScale)
{
	int id;

	db.feeder_cnt = METER_CH_COUNT;
	db.freq = 0;	/* 0:60Hz, 1:50Hz */
	for (id = 0; id < METER_CH_COUNT; id++)
		set_cal_channel_pt_ct(id, wiring, inorm, ct1, zctScale);
}

void build_cal_db1(void)
{
	apply_cal_preset_all_ch(0, 100, 100, 1000);
	commit_db_settings();
}

void build_cal_db2(void)
{
	apply_cal_preset_all_ch(1, 100, 100, 1000);
	commit_db_settings();
}

void build_cal_db3(void)
{
	apply_cal_preset_all_ch(0, 100, 250, 1250);	/* inorm=100%(In=CT1), CT1=250 */
	commit_db_settings();
}

void build_set_db(void)
{
	int id = 0;

	db.feeder_cnt = METER_CH_COUNT;
	db.freq = 0;	/* 0:60Hz, 1:50Hz */

	db.pt[0].wiring = 1;	/* 3P3W */
	db.pt[0].vnorm = 220;
	db.pt[0].PT1 = 220;
	db.pt[0].PT2 = 220;
	db.ct[0].inorm = 50;	/* 정격전류 default 50% */
	db.ct[0].CT1 = 100;
	db.ct[0].CT2 = 1;
	db.ct[0].zctScale = 1000;
	db.ct[0].zctType = 1;

	id = 1;
	db.pt[id].wiring = 1;	/* 1P2W */
	db.pt[id].vnorm = 220;
	db.pt[id].PT1 = 220;
	db.pt[id].PT2 = 220;
	db.ct[id].inorm = 50;	/* 정격전류 default 50% */
	db.ct[id].CT1 = 100;
	db.ct[id].CT2 = 1;
	db.ct[id].zctScale = 1000;
	db.ct[id].zctType = 1;

#if METER_CH_COUNT > 2
	id = 2;
	db.pt[id].wiring = 1;
	db.pt[id].vnorm = 220;
	db.pt[id].PT1 = 220;
	db.pt[id].PT2 = 220;
	db.ct[id].inorm = 50;	/* 정격전류 default 50% */
	db.ct[id].CT1 = 100;
	db.ct[id].CT2 = 1;
	db.ct[id].zctScale = 1000;
	db.ct[id].zctType = 1;
#endif

	db.comm.devId = 1;

	commit_db_settings();
}

/* METER_DEF.pqevt~trend — settings.dat에는 없고 meter[] RAM 전용 */
static void initMeterPqeSettings(int id)
{
	meter[id].transient[0].level = 200;
	meter[id].transient[0].fastChange = 4;
	meter[id].transient[0].holdOff = 500;
	meter[id].transient[0].action = 0;

	meter[id].transient[1].level = 150;
	meter[id].transient[1].fastChange = 4;
	meter[id].transient[1].holdOff = 500;
	meter[id].transient[1].action = 0;

	meter[id].pqevt[PQE_OC].level = 200;
	meter[id].pqevt[PQE_OC].nCyc = 1;
	meter[id].pqevt[PQE_OC].action = 0;
	meter[id].pqevt[PQE_OC].holdOffCyc = 500;

	meter[id].pqevt[PQE_SAG].level = 80;
	meter[id].pqevt[PQE_SAG].nCyc = 1;
	meter[id].pqevt[PQE_SAG].action = 0;
	meter[id].pqevt[PQE_SAG].holdOffCyc = 500;

	meter[id].pqevt[PQE_SWELL].level = 120;
	meter[id].pqevt[PQE_SWELL].nCyc = 1;
	meter[id].pqevt[PQE_SWELL].action = 0;
	meter[id].pqevt[PQE_SWELL].holdOffCyc = 500;

	meter[id].pqevt[PQE_INTR].level = 5;
	meter[id].pqevt[PQE_INTR].nCyc = 1;
	meter[id].pqevt[PQE_INTR].action = 0;
	meter[id].pqevt[PQE_INTR].holdOffCyc = 500;

	meter[id].rcrd[0].pre = DEF_PRE_CYC;	/* [26/12/03] 포맷 후 0 표시 → 기본 10/20 cycle */
	meter[id].rcrd[0].post = DEF_POST_CYC;

	meter[id].pqRpt.active = 1;
	meter[id].trend[0].chan[0] = 1;
	meter[id].trend[0].chan[1] = 2;
}

/* PQE/Transient/Waveform(rcrd)/Trend/PqRpt 설정 블록(pqevt~almSet 직전)을 파일로 영속화.
   이 블록은 settings.dat에 없고 RAM 전용이라 부팅 시 initMeterPqeSettings default로 리셋됨 → 별도 저장 필요. */
#define PQE_DEF_MAGIC 0x50514544u	/* 'PQED' */

int storePqeDef(void) {
	FILE *fp;
	int id, blk = (int)((char *)&meter[0].almSet - (char *)&meter[0].pqevt);
	uint32_t magic = PQE_DEF_MAGIC;

	int ok;

	fsFileLock();
	fp = fsSafeOpen(PQE_DEF_FILE);		/* [26/12/02] 공간 없으면 옛 파일 유지 */
	if (fp == NULL) { fsFileUnlock(); return -1; }
	ok = (fwrite(&magic, sizeof(magic), 1, fp) == 1);
	for (id = 0; id < METER_CH_COUNT; id++)
		ok &= (fwrite(&meter[id].pqevt, blk, 1, fp) == 1);
	ok = (fsSafeClose(PQE_DEF_FILE, fp, ok) == 0);
	fsFileUnlock();
	if (!ok)
		return -1;
	printf("[[Store PqeDef(%s), blk=%d]]\n", PQE_DEF_FILE, blk);
	return 0;
}

/* 부팅 시 로드 — 파일 있으면 initMeterPqeSettings default를 덮어씀(loadAlarmDef 뒤 호출). */
int loadPqeDef(void) {
	FILE *fp;
	int id, blk = (int)((char *)&meter[0].almSet - (char *)&meter[0].pqevt);
	uint32_t magic = 0;

	fp = fsSafeOpenRead(PQE_DEF_FILE);
	if (fp == NULL)
		return -1;
	if (fread(&magic, sizeof(magic), 1, fp) != 1 || magic != PQE_DEF_MAGIC) {
		fclose(fp);
		printf("[[PqeDef invalid, keep defaults]]\n");
		return -1;
	}
	for (id = 0; id < METER_CH_COUNT; id++) {
		if (fread(&meter[id].pqevt, blk, 1, fp) != 1) {
			fclose(fp);
			printf("[[PqeDef short, keep defaults]]\n");
			return -1;
		}
	}
	fclose(fp);
	for (id = 0; id < METER_CH_COUNT; id++) {	/* 0/0 으로 저장된 옛 파일 = 미설정 → 기본값 표시 */
		if (meter[id].rcrd[0].pre == 0 && meter[id].rcrd[0].post == 0) {
			meter[id].rcrd[0].pre = DEF_PRE_CYC;
			meter[id].rcrd[0].post = DEF_POST_CYC;
		}
	}
	printf("[[Load PqeDef(%s)]]\n", PQE_DEF_FILE);
	return 0;
}

/* 문자열 필드 NUL 종단 보장(Modbus로 끝까지 채워 쓰면 종단이 없을 수 있다) */
static void commStrTerm(char *s, int size)
{
	s[size - 1] = '\0';
}

/* 통신 설정 범위 정규화 — 부팅(loadSettings)·buildSettings에서 호출. 범위 밖/미설정(0)은 기본값 */
void commCfgNormalize(COMM_CFG *c)
{
	commStrTerm(c->host, sizeof(c->host));
	commStrTerm(c->mqttHost, sizeof(c->mqttHost));
	commStrTerm(c->mqttClientId, sizeof(c->mqttClientId));
	commStrTerm(c->mqttUser, sizeof(c->mqttUser));
	commStrTerm(c->mqttPass, sizeof(c->mqttPass));
	commStrTerm(c->mqttTopic, sizeof(c->mqttTopic));
	commStrTerm(c->snmpCommunity, sizeof(c->snmpCommunity));
	commStrTerm(c->snmpContact, sizeof(c->snmpContact));
	commStrTerm(c->snmpLocation, sizeof(c->snmpLocation));
	commStrTerm(c->snmpV3User, sizeof(c->snmpV3User));
	commStrTerm(c->snmpV3AuthPass, sizeof(c->snmpV3AuthPass));
	commStrTerm(c->snmpV3PrivPass, sizeof(c->snmpV3PrivPass));
	commStrTerm(c->sntpServer, sizeof(c->sntpServer));

	if (c->host[0] == '\0') strcpy(c->host, "SV300");
	if (c->dhcpEn > 1)      c->dhcpEn = 1;

	/* Modbus — TCP를 끄면 Modbus로는 다시 켤 수 없으므로 0/1 이외는 ON */
	if (c->mbTcpEn > 1)     c->mbTcpEn = 1;
	if (c->tcpPort == 0)    c->tcpPort = 502;
	if (c->devId == 0)      c->devId = 1;

	/* MQTT */
	if (c->mqttEn > 1)      c->mqttEn = 0;
	if (c->mqttPort == 0)   c->mqttPort = 1883;
	if (c->mqttInterval == 0) c->mqttInterval = 30;
	else if (c->mqttInterval < 10)  c->mqttInterval = 10;
	else if (c->mqttInterval > 300) c->mqttInterval = 300;
	if (c->mqttQos > 1)     c->mqttQos = 0;
	if (c->mqttRetain > 1)  c->mqttRetain = 0;
	if (c->mqttKeepAlive == 0) c->mqttKeepAlive = 60;
	c->mqttTls = 0;			/* 1차 미지원 */
	c->mqttFormat = 0;		/* JSON */

	/* SNMP */
	if (c->snmpEn > 1 || c->trapEn > 1) {
		c->snmpEn = 0;
		c->trapEn = 0;
		memset(c->trap_ip, 0, sizeof(c->trap_ip));
	}
	if (c->snmpVer > 2)     c->snmpVer = 0;
	if (c->snmpV3AuthProto > 1) c->snmpV3AuthProto = 0;	/* 0:SHA-1, 1:SHA-256 */
	if (c->snmpCommunity[0] == '\0') strcpy(c->snmpCommunity, "public");

	/* SNTP — Timezone UTC-12:00 ~ +14:00 */
	if (c->useSntp > 1)     c->useSntp = 0;
	if (c->timezone < -720 || c->timezone > 840) c->timezone = 540;

	/* 원격 대시보드 서명링크 — 0/1 이외는 OFF(기본 꺼짐) */
	if (c->remoteEn > 1)    c->remoteEn = 0;
}

int initSettings(int id)
{
	if (id < 0 || id >= METER_CH_COUNT)
		return -1;

	printf("{{initSettings(%d)}}\n", id);

	if (id == 0) {
		memset(&db, 0, sizeof(db));

		db.comm.layoutVer = SETTINGS_LAYOUT_VER;
		db.comm.devId = 1;
		db.comm.tcpPort = 502;
		db.comm.dhcpEn = 0;

		db.comm.ip0[0] = 192;
		db.comm.ip0[1] = 168;
		db.comm.ip0[2] = 9;
#ifdef	DTEST
		db.comm.ip0[3] = 125;
#else
		db.comm.ip0[3] = 124;
#endif
		db.comm.sm0[0] = 255;
		db.comm.sm0[1] = 255;
		db.comm.sm0[2] = 0;
		db.comm.sm0[3] = 0;

		db.comm.gw0[0] = 192;
		db.comm.gw0[1] = 168;
		db.comm.gw0[2] = 1;
		db.comm.gw0[3] = 1;

		db.comm.dns0[0] = 168;
		db.comm.dns0[1] = 126;
		db.comm.dns0[2] = 63;
		db.comm.dns0[3] = 1;

		strcpy((char *)db.comm.host, "SV300");
		db.comm.tcpPort = 502;
		db.comm.dhcpEn = 1;
		db.comm.mbTcpEn = 1;

		/* MQTT — 기본 OFF, 브로커/계정/토픽 빈 값(빈 Client ID·토픽은 SN 기반 기본값) */
		db.comm.mqttPort = 1883;
		db.comm.mqttInterval = 30;
		db.comm.mqttKeepAlive = 60;

		/* SNMP — 기본 OFF, 커뮤니티 public(구 snmp.d 기본값과 동일) */
		strcpy(db.comm.snmpCommunity, "public");

		/* SNTP — 기본 OFF, 서버 빈 값, Timezone 서울 */
		db.comm.timezone = 540;

		db.etc.backlightTime = 1;
		db.etc.brightness = 2;
		db.etc.interval = 2;
		db.etc.Iload = 50;
		db.etc.autorotation = 2;
		db.etc.maxminItv = 3;	/* 26/11/20 값 재정의: 0=None,1=Daily,2=Weekly,3=Monthly — 기본 Monthly 유지 */

		db.freq = 0;	/* 0:60Hz, 1:50Hz */
		db.feeder_cnt = METER_CH_COUNT;

		/* IO 설정 — DI Debounce 기본 16ms(운영범위 4~64, 종전엔 기본값 없어 0 표시) */
		{
			int k;
			for (k = 0; k < (int)(sizeof(db.iom.debounce) / sizeof(db.iom.debounce[0])); k++)
				db.iom.debounce[k] = 16;
		}
	}

	db.pt[id].wiring = WM_3LN3CT;
	db.pt[id].vnorm = 220;
	db.pt[id].PT1 = 220;
	db.pt[id].PT2 = 220;

	db.ct[id].inorm = 50;	/* 정격전류 default 50% (CT1 대비) */
	if (id == 0) {
		db.ct[id].CT1 = 250;
	} else {
		db.ct[id].CT1 = 100;
	}
	db.ct[id].CT2 = 1;
	db.ct[id].zctScale = (id == 0) ? 1000 : 1000;
	db.ct[id].zctType = 1;

	initMeterPqeSettings(id);

	return 0;
}



int buildSettings(int id)
{
	int ret=0, i;
	float ptratio;
	CNTL_DATA	*_pcntl = &meter[id].cntl;

	/* freq enum(0:60/1:50) 정규화 — 구버전 Hz저장(60/50) 마이그레이션 포함 */
	db.freq = (db.freq == 50 || db.freq == 1) ? 1 : 0;

	/* 설정 기본값 정규화 — 0(미설정/클리어)이면 default 적용 */
	if (db.ct[id].I_start == 0) db.ct[id].I_start = 1;		/* 기동전류 계수 default 1 */
	if (db.ct[id].nTurns == 0)  db.ct[id].nTurns = 1;		/* CT 관선수 default 1 (0=미설정/오설정 → 1) */
	if (db.ct[id].inorm == 0)   db.ct[id].inorm = 50;		/* 정격전류 default 50% (CT1 대비) */
	if (db.ct[id].CT1 == 0)     db.ct[id].CT1 = 100;		/* CT 1차 default 100 */
	if (db.pt[id].vnorm == 0)   db.pt[id].vnorm = 220;		/* 정격전압 default 220 */
	if (db.pt[id].PT1 == 0)     db.pt[id].PT1 = 220;
	if (db.pt[id].PT2 == 0)     db.pt[id].PT2 = 220;
	if (id == 0) {
		for (i = 0; i < (int)(sizeof(db.iom.debounce) / sizeof(db.iom.debounce[0])); i++)
			if (db.iom.debounce[i] == 0) db.iom.debounce[i] = 16;	/* DI Debounce default 16ms (기존 settings 0 보정) */
	}

	meter[id].meter.vType = (uint16_t)db.pt[id].wiring;

	if (id == 0) {
		if (db.comm.devId > 250) {
			printf("*** Invalid devId = %d\n", db.comm.devId);
			ret = -1;
		}
		commCfgNormalize(&db.comm);
	}

	if (db.pt[id].wiring > SIMULATION) {
		printf("*** Invalid wiring mode = %d\n", db.pt[id].wiring);
		ret = -1;
	}

	/* CT type(CT2)은 설정(CT_DEF)에서 사용 — hwModel 미사용으로 덮어쓰기 제거 */
	printf("[CT type = %d, HW Version = %d]\n", db.ct[id].CT2, getHwVersion());

	_pcntl->I_start = CT_INORM_A(id) * db.ct[id].I_start/1000.;
	printf("[start Current = %f, %d, %d]\n", _pcntl->I_start, db.ct[id].inorm, db.ct[id].I_start);

	// 정격전압이 150V 보다 적으면 phase volt. gain을 2로 한다 
	// 2017-11-23, vnorm을 PT2로 변경한다, VNORM은 sag/swell 기준값으로 사용한다 
	//if (db[id].vnorm < 150) {

	meter[id].cntl.pga_vgain = 1;	// 2x
	meter[id].cntl.wh_scale = 2;	// 전압이 1/2이므로 wh를 2배한다 
	meter[id].cntl.pthreshold = getThresHold(db.ct[id].CT2);
	// 2021-7-7, pt ration 구하는 과정에서 정수비가 아닌경우 오류 발생함.// 	
	ptratio = (float)db.pt[id].PT1/db.pt[id].PT2;	
	meter[id].cntl.vscale    = (V_FULL/RMS_MAX) *ptratio/2;
	meter[id].cntl.wv_vscale = (V_FULL/WAVE_MAX)*ptratio/2; //(V_FULL/WAVE_MAX)/2;	
	meter[id].cntl.wscale    = (V_FULL)*(ptratio)/2;
	
	//meter[id].cntl.wv_vscale = (V_FULL/WAVE_MAX)/2;
	meter[id].cntl.wv_vscale = (V_FULL/WAVE_MAX)*10/2;
	meter[id].wv.vscale = meter[id].cntl.wv_vreverse = ptratio/10.;
		
	switch (db.ct[id].CT2) {	
	case CT_5A:		
		// 부담저항 : 66.6
		if (getHwVersion() == 0) {
			meter[id].cntl.iscale    = I_FULL_5A/RMS_MAX  * db.ct[id].CT1/5.; 		
			meter[id].cntl.wscale   *= I_FULL_5A*(db.ct[id].CT1/5.);
			meter[id].cntl.pga_igain = 0;	// 1x
			meter[id].cntl.inoload   = RMS_MAX*I_NOLOAD_5A/I_FULL_5A;	// 2020-4-3, CT ration 적용전에 처리해야 한다 
			//meter[id].cntl.inoload   = db.ct[id].CT1/5.*I_NOLOAD_5A;	// -> 전류에 해당하는 raw 값으로 변환한다 
		
			// CT1이 적으면 계단파로 표시된다 
			//meter[id].cntl.wv_iscale = I_FULL_5A/WAVE_MAX * db.ct[id].CT1/5.; 	
			meter[id].cntl.wv_iscale = I_FULL_5A/WAVE_MAX * 2000;	// ~10617
			meter[id].wv.iscale   = meter[id].cntl.wv_ireverse = (db.ct[id].CT1/5)/2000.;
			// add pulse config
			meter[id].cntl.CFxDEN    = CFxDEN_5A;
		}
		else {
			// 부담저항 : 20
			meter[id].cntl.iscale    = I_FULL_5AN/RMS_MAX  * db.ct[id].CT1/5.; 		
			meter[id].cntl.wscale   *= I_FULL_5AN*(db.ct[id].CT1/5.);
			meter[id].cntl.pga_igain = 0;	// 1x
			meter[id].cntl.inoload   = RMS_MAX*I_NOLOAD_5AN/I_FULL_5AN;	// 2020-4-3, CT ration 적용전에 처리해야 한다 
			//meter[id].cntl.inoload   = db.ct[id].CT1/5.*I_NOLOAD_5A;	// -> 전류에 해당하는 raw 값으로 변환한다 
		
			// CT1이 적으면 계단파로 표시된다 
			//meter[id].cntl.wv_iscale = I_FULL_5A/WAVE_MAX * db.ct[id].CT1/5.; 	
			meter[id].cntl.wv_iscale = I_FULL_5AN/WAVE_MAX * 2000;	// ~10617
			meter[id].wv.iscale   = meter[id].cntl.wv_ireverse = (db.ct[id].CT1/5)/2000.;
			// add pulse config
//			meter[id].cntl.CFxDEN    = CFxDEN_5AN;			
			meter[id].cntl.CFxDEN    = CFxDEN_5AN - getHwVersion();			
		}
		break;
		
	case CT_100mA:
	case CT_333mV:		
		meter[id].cntl.iscale    = I_FULL_100mA/RMS_MAX  * (db.ct[id].CT1/50.)/2; 				
		meter[id].cntl.wscale   *= I_FULL_100mA*(db.ct[id].CT1/50.)/2;
		meter[id].cntl.pga_igain  = 0;	// 1x
		meter[id].cntl.inoload   = RMS_MAX*I_NOLOAD_100mA/I_FULL_100mA;	// 2020-4-3, CT ration 적용전에 처리해야 한다 
		//meter[id].cntl.inoload   = db.ct[id].CT1/50.*I_NOLOAD_100mA;
	
		// CT1이 적으면 계단파로 표시된다 
		//meter[id].cntl.wv_iscale = I_FULL_100mA/WAVE_MAX * (db.ct[id].CT1/50.)/2; 		
		meter[id].cntl.wv_iscale = I_FULL_100mA/WAVE_MAX * 200; // ~11000	
		meter[id].wv.iscale   = meter[id].cntl.wv_ireverse = (db.ct[id].CT1/50.)/200.;
		// add pulse config
		meter[id].cntl.CFxDEN    = CFxDEN_100mA;
		break;
		
	// wave 표시와 관련된 수정 필요하다 ...
	case CT_RCT:
		if (FREQ_HZ(db.freq) == 60) {
			meter[id].cntl.iscale    = I_FULL_RCT_60Hz / RMS_MAX;			
			meter[id].cntl.wscale   *= I_FULL_RCT_60Hz;		
			meter[id].cntl.wv_iscale = I_FULL_RCT_60Hz / WAVE_MAX;
		}
		else {
			meter[id].cntl.iscale    = I_FULL_RCT_50Hz / RMS_MAX;			
			meter[id].cntl.wscale   *= I_FULL_RCT_50Hz;			
			meter[id].cntl.wv_iscale = I_FULL_RCT_50Hz / WAVE_MAX;
		}
		
		// 500 ~ 1000(GAIN=2)
		if (db.ct[id].CT1 > 500 && db.ct[id].CT1 <= 1000) {
			meter[id].cntl.iscale /= 2; 
			meter[id].cntl.wscale /= 2;
			meter[id].cntl.pga_igain = 2;		// 4x						
			meter[id].cntl.wv_iscale /= 2;
		}	
		// 1000 ~ 3000(GAIN=1)
		else if (db.ct[id].CT1 > 1000 && db.ct[id].CT1 <= 3000) {
			meter[id].cntl.pga_igain = 1;		// 2x
			meter[id].cntl.wv_iscale *= 10;
		}
		// 500A(GAIN=4)
		else {	
			meter[id].cntl.iscale /= 4;			
			meter[id].cntl.wscale /= 4;
			meter[id].cntl.wv_iscale /= 4;			
			meter[id].cntl.pga_igain = 3;		// 8x
		}
		break;	
	}

	/* [nTurns] CT 관선수(관통 턴수)만큼 전류·전력 스케일을 나눈다 — N턴 관통 시 CT는 N배 전류를 봄.
	   예: 실제 100A·2턴 → 100/2=50A 표시. iscale(상전류)·wscale(전력=V*I→에너지 반영)·파형전류(reverse).
	   In(igscale)은 아래에서 5A는 iscale(=/nTurns) 복사로 반영, ZCT는 독립(관선수 무관). */
	if (db.ct[id].nTurns > 1) {
		meter[id].cntl.iscale      /= db.ct[id].nTurns;
		meter[id].cntl.wscale      /= db.ct[id].nTurns;
		meter[id].wv.iscale        /= db.ct[id].nTurns;
		meter[id].cntl.wv_ireverse /= db.ct[id].nTurns;
	}

	if (db.ct[id].CT2 == CT_5A) {
		meter[id].cntl.pga_ingain = 0;	// 1x
		meter[id].cntl.igscale = meter[id].cntl.iscale;		// In의 scale은 Ia,Ib,Ic와 같다
	}
	else {	
		// 200mA:1.5mA CT 만 지원한다 
		meter[id].cntl.pga_ingain = 2;	// 4x
		/* [26/11/10] ZCT Type(7606) 반영: 3=2000:1(QZ3CT), 2=200mA:1.5mA(3.2Ω 기준 재계산),
		 *  0·1(기본값)=종전 상수 유지(미검증) */
		if (db.ct[id].zctType == 3)
			meter[id].cntl.igscale = IZ_FULL_2000/RMS_MAX;
		else if (db.ct[id].zctType == 2)
			meter[id].cntl.igscale = IZ_FULL/RMS_MAX;
		else
			meter[id].cntl.igscale = IZ_FULL_LEGACY/RMS_MAX;
//		switch (db.ct[id].zctType) {
//		case 0:	// none
//			meter[id].cntl.pga_ingain = 0;	// 2x
//			meter[id].cntl.igscale = 0;	// 1x
//			break;
//		
//		case 1:	// 100mV@200mA, rb=66.6 ohm, unused			
//			meter[id].cntl.pga_ingain = 1;	// 2x
//			meter[id].cntl.igscale = 12.856/RMS_MAX * (db.ct[id].CT1/50.)/2; 		
//			break;
//		
//		case 2:	// 1.5mA@200mA, rb=66.6, unsed		
//			meter[id].cntl.pga_ingain = 0;	// 1x
//			meter[id].cntl.igscale = 1.416/RMS_MAX * (db.ct[id].CT1/50.)/2; 		
//			break;		
//		
//		case 3:	// 0.1mA@200mA, rb=66.6, unused
//			meter[id].cntl.pga_ingain = 2;	// 8x
//			meter[id].cntl.igscale = 1.416/RMS_MAX * (db.ct[id].CT1/50.); 		
//			break;
//		}
	}
	
	// zct 2nd Scale
	if (db.ct[id].zctScale == 0) {
		db.ct[id].zctScale = 1000;
	}
			
	printf("iscale: %f\n", meter[id].cntl.iscale);
	printf("igscale: %f\n", meter[id].cntl.igscale);
	printf("vscale: %f\n", meter[id].cntl.vscale);
	printf("wscale: %f\n", meter[id].cntl.wscale);
	
	
	switch (db.etc.interval) {
	case 0:
		meter[id].cntl.dInterval = 1*60;
		break;
	case 1:
		meter[id].cntl.dInterval = 5*60;
		break;	
	case 2:
		meter[id].cntl.dInterval = 15*60;
		break;	
	case 3:
		meter[id].cntl.dInterval = 30*60;
		break;	
	case 4:
		meter[id].cntl.dInterval = 60*60;
		break;	
	default:
		db.etc.interval = 0;
		meter[id].cntl.dInterval = 1*60;		
		break;
	}
	
	meter[id].cntl.sumMax = 5;	// 10/12 rms를 읽고 1초 평균 계산한다 
	meter[id].cntl.nFastRMS = FREQ_HZ(db.freq)*2;
	
	meter[id].cntl.freqLo[0] = FREQ_HZ(db.freq) - FREQ_HZ(db.freq)*0.01;
	meter[id].cntl.freqHi[0] = FREQ_HZ(db.freq) + FREQ_HZ(db.freq)*0.01;
	meter[id].cntl.freqLo[1] = FREQ_HZ(db.freq) - FREQ_HZ(db.freq)*0.06;
	meter[id].cntl.freqHi[1] = FREQ_HZ(db.freq) + FREQ_HZ(db.freq)*0.04;
	
	meter[id].cntl.uLo[0] = db.pt[id].vnorm - db.pt[id].vnorm*0.1;
	meter[id].cntl.uHi[0] = db.pt[id].vnorm + db.pt[id].vnorm*0.1;
	meter[id].cntl.uLo[1] = db.pt[id].vnorm - db.pt[id].vnorm*0.15;
	meter[id].cntl.uHi[1] = db.pt[id].vnorm + db.pt[id].vnorm*0.1;	
	
			
// initSag 호출하는 부분으로 이동	
//	
//	if (db[id].wiring == WM_3P4W || meter[id].cntl.sagSwellMask == WM_3P3W) 
//		meter[id].cntl.sagSwellMask = 7;
//	else
//		meter[id].cntl.sagSwellMask = 0;

	//printf("sag   : %d, %d\n", db[id].Sag_lvl, db[id].Sag_cyc);
	//printf("swell : %d, %d\n", db[id].Swell_lvl, db[id].Swell_cyc);
	printf("devId=%d\n", db.comm.devId);

#ifdef METER_TEST_DATA
	// alarm db
	db.comm.timezone = 540;
#endif	
	

#ifdef METER_TEST_DATA
	// trend
	meter[id].trend[0].active = 0;
	meter[id].trend[0].interval = 1;
	
	i=0;
	meter[id].trend[0].chan[i++] = 2;	// Freq
	meter[id].trend[0].chan[i++] = 3;	// U
	meter[id].trend[0].chan[i++] = 4;	// 
	meter[id].trend[0].chan[i++] = 5;	// 
	
	meter[id].trend[0].chan[i++] = 13;	// I
	meter[id].trend[0].chan[i++] = 14;	// 
	meter[id].trend[0].chan[i++] = 15;	// 
	meter[id].trend[0].chan[i++] = 22;	// P
	
	meter[id].trend[0].chan[i++] = 26;	// Q
	meter[id].trend[0].chan[i++] = 34;	// S	
#endif	
	//
	//
	// sag range
	if (meter[id].pqevt[PQE_SAG].level > 90 || meter[id].pqevt[PQE_SAG].level < 10) {		
		printf("@@@ invalid sag level = %d\n", meter[id].pqevt[PQE_SAG].level);
		meter[id].pqevt[PQE_SAG].level=90;
	}	
	// intr range
	if (meter[id].pqevt[PQE_INTR].level < 5) {		
		printf("@@@ invalid intr level = %d\n", meter[id].pqevt[PQE_INTR].level);
		meter[id].pqevt[PQE_INTR].level=5;
	}	
	// swell range		
	if (meter[id].pqevt[PQE_SWELL].level < 110 || meter[id].pqevt[PQE_SWELL].level > 180) {
		printf("@@@ invalid swell level = %d\n", meter[id].pqevt[PQE_SWELL].level);
		meter[id].pqevt[PQE_SWELL].level = 110;
	}	
	// 2025-3-20, 범위를 0 ~ 200으로 처리
	// oc range 
	if (meter[id].pqevt[PQE_OC].level > 200) {
		printf("@@@ invalid swell level = %d\n", meter[id].pqevt[PQE_OC].level);
		meter[id].pqevt[PQE_OC].level = 200;
	}	
	
#ifdef METER_TEST_DATA	
	//	
	// transient voltage, current
	//
	meter[id].transient[0].level = 200;		// 0:disabled, 100 ~ 200%
	meter[id].transient[0].fastChange = 4;	// 0:disabled, 1 ~ 10%
	meter[id].transient[0].holdOff = 500;	// 500ms
	meter[id].transient[0].action = 1;			// capture
	
	meter[id].transient[1].level = 150;		// 0:disabled, 100 ~ 200%
	meter[id].transient[1].fastChange = 4;	// 0:disabled, 1 ~ 10%
	meter[id].transient[1].holdOff = 500;	// 500ms
	meter[id].transient[1].action = 1;			// capture
#endif	
	
	for (i=0; i<2; i++) {
		if (meter[id].transient[i].level < 120 || meter[id].transient[i].level > 300) {		// 0:disabled, 120 ~ 200%
			meter[id].transient[i].level = 200;
		}	
	}	
	
	i=0;
	if (meter[id].transient[i].fastChange > 10) {	// 0:disabled, 1 ~ 10%	
		meter[id].transient[i].fastChange = 4;
	}
	
	i=1;
	if (meter[id].transient[i].fastChange > 10) {	// 0:disabled, 1 ~ 10%	
		meter[id].transient[i].fastChange = 4;
	}
	//
	//
	//
#ifdef METER_TEST_DATA	
	// sag
	meter[id].pqevt[PQE_SAG].level=80;
	meter[id].pqevt[PQE_SAG].nCyc=1;
	meter[id].pqevt[PQE_SAG].action = 1;
	meter[id].pqevt[PQE_SAG].holdOffCyc = 500;	// 500ms
	meter[id].pqevt[PQE_SAG].do_action = 3;
	// OC
	meter[id].pqevt[PQE_OC].level=200;
	meter[id].pqevt[PQE_OC].nCyc=1;
	meter[id].pqevt[PQE_OC].action = 1;
	meter[id].pqevt[PQE_OC].holdOffCyc = 500;	// 500ms
	// // sag
	meter[id].pqevt[PQE_SAG].level=80;
	meter[id].pqevt[PQE_SAG].nCyc=1;
	meter[id].pqevt[PQE_SAG].action = 1;
	meter[id].pqevt[PQE_SAG].holdOffCyc = 500;	// 500ms
	// // swell
	meter[id].pqevt[PQE_SWELL].level=120;
	meter[id].pqevt[PQE_SWELL].nCyc=1;
	meter[id].pqevt[PQE_SWELL].action = 1;
	meter[id].pqevt[PQE_SWELL].holdOffCyc = 500;	// 500ms
	// // Interruption
	meter[id].pqevt[PQE_INTR].level=5;
	meter[id].pqevt[PQE_INTR].nCyc=1;
	meter[id].pqevt[PQE_INTR].action = 1;
	meter[id].pqevt[PQE_INTR].holdOffCyc = 500;	// 500ms, not used
#endif	

	return ret;
}


void initExtSettings(int id)
{
	int i;	
	
//	memcpy(pComm->ip0, def_ip, sizeof(def_ip));
//	memcpy(pComm->sm0, def_sm, sizeof(def_sm));
//	memcpy(pComm->gw0, def_gw, sizeof(def_gw));
//	memcpy(pComm->dns0, def_dn, sizeof(def_dn));

//	pComm->tcpPort = 502;
//	
//#ifdef _GATEWAY_	
//	pComm->g35k_sb[0].enable = 0;
//	pComm->g35k_sb[0].devId = 1;
//	pComm->g35k_sb[1].enable = 0;
//	pComm->g35k_sb[1].devId = 2;
//#endif
	for (i=0; i<4; i++) {
		meter[id].trend[i].active = 0;
	}
	
	for (i=0; i<4; i++) {
		meter[id].transient[0].action = 0;
	}
	
	for (i=0; i<4; i++) {
		meter[id].pqevt[i].action = 0;
	}
	
	
#ifdef _IOMODULE_
	// 2017-10-18, IOM 초기 설정값 변경 (DI Mode, DO Time =100)
	//piom[0].modType = 0;			
	// 2018-4-17, DIM8로 수정
	for (i=0; i<8; i++) {
		piom[0].diType[i] = 0;
		piom[0].debounce[i] = 16;	/* DI Debounce 기본 16ms (운영범위 4~64) */
	}
	for (i=0; i<8; i++) {
		piom[0].piConst[i] = 1;
	}
	for (i=0; i<2; i++) {
		piom[0].doMode[i] = 0;
		piom[0].doType[i] = 0;
		piom[0].doTimer[i] = 100;
	}
	memcpy(piom[0].ts, meter[0].meter.tod, sizeof(TIME_STAMP));
#endif	
}

int buildExtSettings(int id)
{
//	COMM_CFG *pcom = &piocfg->com;
//	IO_CFG *piom = piocfg->io;
	int i, j, ret=0;
	ALARM_DEF *paset = &meter[id].almSet;
	COMM_CFG *pComm=&db.comm;

	if (id == 0) {
		printf("ipaddress = %d.%d.%d.%d\n", pComm->ip0[0], pComm->ip0[1], pComm->ip0[2], pComm->ip0[3]);
		printf("netmask  = %d.%d.%d.%d\n", pComm->sm0[0], pComm->sm0[1], pComm->sm0[2], pComm->sm0[3]);
		printf("Gateway  = %d.%d.%d.%d\n", pComm->gw0[0], pComm->gw0[1], pComm->gw0[2], pComm->gw0[3]);
		printf("DNS      = %d.%d.%d.%d\n", pComm->dns0[0], pComm->dns0[1], pComm->dns0[2], pComm->dns0[3]);
		printf("MAC      = %02x:%02x:%02x:%02x\n", pcal->mac[0], pcal->mac[1], pcal->mac[2], pcal->mac[3]);
	}

	
#if 0		// 레거시 자동 doType 매핑 로직: 현재는 사용자 설정값을 그대로 유지하므로 참고용으로만 보존
	// 초기화
	for(i=0; i<IOMAX_DO; i++)
		piocfg->doType[i] = DOTYPE_OUT;

	// alarm do check
	for(i=0; i<32; i++) {
		if(paset->set[i].do_action != 0) {
			piocfg->doType[paset->set[i].do_action-1] = DOTYPE_ALM;			// alarm set
			printf("[alarm output channel(%d, %d)]\n", i, paset->set[i].do_action);
		}
	}
	// event do check
	for(i=0; i<4; i++) {
		if(meter[id].pqevt[i].do_action != 0) {
			piocfg->doType[meter[id].pqevt[i].do_action-1] = DOTYPE_EVENT;			// event set
			printf("[event output channel(%d, %d)]\n", i, meter[id].pqevt[i].do_action);
		}
	}
#endif
	
#ifdef _IOMOD_	
	// alarm output mod, point 초기화 
	meter[id].cntl.almMod = meter[id].cntl.almPoint = 0;
	// 2017-11-22
	meter[id].cntl.evtMod = meter[id].cntl.evtPoint = 0;
	
	// 2018-4-17, DIM8로 수정
	for (i=0; i<2; i++) {
		for (j=0; j<8; j++) {
			if (piom[i].diType[j] != 0 && piom[i].diType[j] != 1) {
				printf("!!! (%d,%d) Bad DI type = %d\n", i, j, piom[i].diType[j]);
				ret = -1;
			}
			
			if (piom[i].debounce[j] < 4 || piom[i].debounce[j] > 64) {
				printf("!!! (%d,%d) Out of range DI debounce = %d\n", i, j, piom[i].debounce[j]);
				ret = -1;
			}
		}

				
		for (j=0; j<2; j++) {
			// relay output
			if (piom[i].doType[j] == DOTYPE_OUT) {
			}
			// alarm output, 여러 DO 채널이 알람타입이라 해도 첫번째 정의된 DO 채널을 alarm output용으로 사용
			else if (piom[i].doType[j] == DOTYPE_ALM) {
				// module 타입이 DIO 일때만 alarm Output 
				if (meter[id].cntl.almMod == 0) {
					meter[id].cntl.almMod = i+1;
					meter[id].cntl.almPoint = j+1;
					printf("[alarm output channel(%d, %d)]\n", meter[id].cntl.almMod, meter[id].cntl.almPoint);
				}
			}
			// 2017-11-22, sag-swell event
			else if (piom[i].doType[j] == DOTYPE_EVENT) {
				if (meter[id].cntl.evtMod == 0) {
					meter[id].cntl.evtMod = i+1;
					meter[id].cntl.evtPoint = j+1;
					printf("[event output channel(%d, %d)]\n", meter[id].cntl.evtMod, meter[id].cntl.evtPoint);
				}
			}
			else {
				printf("!!! (%d,%d) Bad DO type = %d\n", i, j, piom[i].doType[j]);
				ret = -1;
			}
			
			if (piom[i].doMode[j] != 0 && piom[i].doMode[j] != 1) {
				printf("!!! (%d,%d) Bad DO mode = %d\n", i, j, piom[i].doMode[j]);
				ret = -1;
			}			
			if (piom->doTimer[j] < 100 || piom[i].doTimer[j] > 9999) {
				printf("!!! (%d,%d) Bad DO mode = %d\n", i, j, piom[i].doTimer[j]);
				ret = -1;
			}					
		}
	}
#endif	
	return ret;
}


int pushWaveForm(void)
{

}

void dump(uint8_t *buf, int n) {
	int i;
	
	for (i=0; i<n; i++) {
		printf("%02x ", buf[i]);
		if ((i+1)%16 == 0) printf("\n");		
	}
	printf("\n");
}

int loadHwSettings(METER_CAL *pcal) {
	uint16_t crc;
	
	printf("sizeof(METER_CAL) = %d\n", sizeof(METER_CAL));
	ChipEepRead(0, pcal, sizeof(METER_CAL));
	crc = gencrc_modbus((uint8_t *)pcal, sizeof(METER_CAL));
	
	if (crc == 0) {
//		dump((void *)pcal, sizeof(METER_CAL));
		return 0;
	}
	else {
		printf("{{Can't load HW Settings, crc=%04x/%04x, magic=%04x ...}}\n", crc, pcal->crc, pcal->magic);		
//		dump((void *)pcal, sizeof(METER_CAL));
		memset(pcal, 0, sizeof(METER_CAL));
		pcal->hwModel = (METER_CH_COUNT == 2) ? 1 : 0;	/* 빌드 기본값: 2CH=1, 3CH=0 (콘솔로 변경 가능) */
		storeHwSettings(pcal);
		return -1;
	}
}

void storeHwSettings(METER_CAL *pcal) {
	pcal->magic = 0x1234;
	pcal->crc = gencrc_modbus((uint8_t *)pcal, sizeof(METER_CAL)-2);
	ChipEepWrite(0, pcal, sizeof(METER_CAL));
	
	printf("storeHwSettings, crc=%04x\n", pcal->crc);
//	dump((void *)pcal, sizeof(METER_CAL));
}

/* settings.dat 없음·크기 불일치 — initSettings 후 build_set_db로 PT/CT 통일 */
static void recreate_settings_dat(const char *banner)
{
	int id;
	FILE *fp;

	for (id = 0; id < METER_CH_COUNT; id++) {
		initSettings(id);
		initExtSettings(id);
	}
	build_set_db();
	fp = fsSafeOpen(SETTING_FILE);		/* [26/12/02] 공간 없으면 옛 파일 유지 */
	if (fp != NULL) {
		int ok = (fwrite(&db, 1, sizeof(db), fp) == sizeof(db));
		if (fsSafeClose(SETTING_FILE, fp, ok) == 0 && banner != NULL)
			printf("%s\n", banner);
	}
}

/* feeder_cnt = wiring이 NOT_USED가 아닌 PT 개수 (웹/서버 Feeder 화면 구성 기준) */
uint16_t countFeeders(PT_DEF *pt)
{
	int i;
	uint16_t n = 0;
	for (i = 0; i < MAX_CH; i++)
		if (pt[i].wiring != NOT_USED)
			n++;
	return n;
}

/* pdb->pt[0..MAX_CH-1].wiring 을 순차 스캔해 논리 피더를 물리 미터/CT슬롯에 배정 (NOT_USED 는 건너뜀·valid=0).
 *  단상(IS_WM_1LN1CT)은 미터 하나의 CT 슬롯 0/1/2를 순차 소비, 이미 쓴 슬롯이면 다음 미터로.
 *  그 외 활성 배선은 미터를 통째로 사용. meter >= METER_CH_COUNT 이면 valid=0(초과분 미배정).
 *  feeder_cnt 에 의존하지 않음 — 부팅 시 initADE9000(ADC_REDIRECT/UGAIN)이 copySimpleMap 의
 *  feeder_cnt 갱신보다 먼저 돌아 기본값(METER_CH_COUNT)으로 1~3 피더만 배정되던 문제 수정.
 *  반환: 유효 배정된 피더 수. */
int buildFeederMap(FEEDER_MAP map[MAX_CH])
{
	int f, nvalid=0;
	int meterIdx = -1;		/* 현재 미터 인덱스 */
	int slot = 3;			/* 현재 단상 미터에서 다음 CT 슬롯(3=열린 미터 없음) */
	int curSingle = 0;

	memset(map, 0, sizeof(FEEDER_MAP) * MAX_CH);

	for (f = 0; f < MAX_CH; f++) {
		uint16_t wm = pdb->pt[f].wiring;

		if (wm == NOT_USED)
			continue;

		if (IS_WM_1LN1CT(wm)) {
			if (!curSingle || slot >= 3) {
				meterIdx++;
				curSingle = 1;
				slot = 0;
			}
			map[f].meter  = (uint8_t)meterIdx;
			map[f].slot   = (uint8_t)slot;
			map[f].vphase = (int8_t)(wm - WM_1LN1CT_L1);	/* 0~2 */
			map[f].is3ph  = 0;
			slot++;
		}
		else {	/* 3상/2element 등 — 미터 통째 */
			meterIdx++;
			curSingle = 0;
			slot = 3;
			map[f].meter  = (uint8_t)meterIdx;
			map[f].slot   = 0;
			map[f].vphase = -1;
			map[f].is3ph  = 1;
		}

		map[f].valid = (meterIdx < METER_CH_COUNT) ? 1 : 0;
		if (map[f].valid)
			nvalid++;
	}
	return nvalid;
}

int loadSettings(SETTINGS	*pdb)
{
	int ret=0, id;
	FILE *fp;
	fp = fsSafeOpenRead(SETTING_FILE);
	if (fp == NULL) {
		printf("{{Can't load Settings}}\n");
		recreate_settings_dat("[[Create Default Settings(" SETTING_FILE ")]]");
		ret = -1;
	}
	else {
		long fsize;

		fseek(fp, 0, SEEK_END);
		fsize = ftell(fp);
		fseek(fp, 0, SEEK_SET);
		if (fsize != (long)sizeof(db)) {
			printf("{{Settings file size mismatch (%ld != %u), re-init}}\n",
			       fsize, (unsigned)sizeof(db));
			fclose(fp);
			recreate_settings_dat("[[Settings re-created (" SETTING_FILE ")]]");
			ret = -1;
		} else {
			fread(&db, 1, sizeof(db), fp);
			fclose(fp);
			if (db.comm.layoutVer != SETTINGS_LAYOUT_VER) {
				printf("{{Settings layout ver mismatch (%04x != %04x), re-init}}\n",
				       db.comm.layoutVer, SETTINGS_LAYOUT_VER);
				recreate_settings_dat("[[Settings re-created (layout ver)]]");
				ret = -1;
			} else {
				printf("loadSettings ok\n");
			}
		}
	}

	commCfgNormalize(&db.comm);

	memcpy(&meter[0].setting, &db, sizeof(SETTINGS));

	for (id = 0; id < METER_CH_COUNT; id++) {
		/* settings.dat는 SETTINGS만 저장 — PQE 미초기화 시 기본값 */
		if (meter[id].pqevt[PQE_SAG].nCyc == 0)
			initMeterPqeSettings(id);
	}

	for (id = 0; id < METER_CH_COUNT; id++)
		buildSettings(id);

	/* [수정] buildSettings가 db에 default(I_start=1·inorm=50·CT1=100 등)를 적용한 뒤 레지스터맵 재동기화.
	   위 memcpy(1110)는 default 적용 前이라, web/Modbus(meter[0].setting)에 I_start=0으로 보이던 버그 해결. */
	memcpy(&meter[0].setting, &db, sizeof(SETTINGS));

	for (id = 0; id < METER_CH_COUNT; id++)
		buildAlarmSettings(id);

	for (id = 0; id < METER_CH_COUNT; id++)
		buildExtSettings(id);

	// setting을 backup영역으로 복사한다
//	memcpy(pdbk, pdb, sizeof(SETTINGS));		
	
	return ret;
}


int saveSettings(SETTINGS	*pdb) {
	FILE *fp;
	int ret;

	fsFileLock();
	fp = fsSafeOpen(SETTING_FILE);		/* [26/12/02] 공간 없으면 옛 설정 파일 유지 */
	ret = -1;
	if (fp != NULL) {
		int ok = (fwrite(pdb, 1, sizeof(SETTINGS), fp) == sizeof(SETTINGS));
		if (fsSafeClose(SETTING_FILE, fp, ok) == 0) {
			printf("[[Save Settings(%s)]]\n", SETTING_FILE);
			ret = 0;
		}
	}
	fsFileUnlock();
	return ret;
}


void getTimeStamp(uint16_t *dst)
{
	//memcpy(dst, meter[0].meter.tod, sizeof(TIME_STAMP));
	//dst[5] = dst[5]*1000+getTickMsec();
	memcpy(dst, &freezeTod, sizeof(TIME_STAMP));
}


void getFloatStr(float v, char *pbuf) {
	float av;

	if (isnan(v)) {
		strcpy(pbuf, "----");
		return;
	}
	
	av = fabs(v);	
		
	if (av < 10) {
		sprintf(pbuf, "%.3f", v);
	}
	else if (av < 100) {
		sprintf(pbuf, "%.2f", v);
	}
	else if (av < 1000) {
		sprintf(pbuf, "%.1f", v);
	}
	else {
		sprintf(pbuf, "%.0f", v);
	}
}

//void resetMaxMin() {
//	memset(pmm, 0, sizeof(MAXMIN));
//	pmm->rstTime = sysTick1s;
//}

int updateMaxMin(MAXMIN_DATA *pmm, float comp) {
	int change=0;
	
	// min 초기값이 0으로 고정되는 문제 처리, 또는 NAN 경우 처리
	if (pmm->max == 0 && pmm->min == 0 || isnan(pmm->max) || isnan(pmm->min)) {
		pmm->max = pmm->min = comp;
	}
	else {
		if (pmm->max < comp) {
			pmm->max = comp;
			pmm->max_ts = sysTick1s;
			change++;
		}

		if (pmm->min > comp) {
			pmm->min = comp;
			pmm->min_ts = sysTick1s;
			change++;
		}	
	}
	return change;
}

int maxMinRmsFreq(int id)
{
	int i, changeF=0;
	MAXMIN *pmm;

	if (id < 0 || id >= METER_CH_COUNT)
		return 0;
	pmm = &meter[id].maxmin;

	if (meter[id].cntl.online3++ < 5) return 0;
	
	pmm->fr += updateMaxMin(&pmm->Freq, meter[id].meter.Freq);
	
	for (i=0; i<4; i++) {
		pmm->fr += updateMaxMin(&pmm->U[i], meter[id].meter.U[i]);
	}
	//changeF += updateMaxMin(&meter[id].cntl.maxmin.Ubalance, meter[0].meter.Ubalance);
	for (i=0; i<4; i++) {
		pmm->fr += updateMaxMin(&pmm->Upp[i], meter[id].meter.Upp[i]);
	}	
	//changeF += updateMaxMin(&meter[id].cntl.maxmin.UppBalance, meter[0].meter.UppBalance);
	for (i=0; i<4; i++) {
		pmm->fr += updateMaxMin(&pmm->I[i], meter[id].meter.I[i]);
	}	
	pmm->fr += updateMaxMin(&pmm->Itot, meter[id].meter.Itot);
	pmm->fr += updateMaxMin(&pmm->In, meter[id].meter.In);
	pmm->fr += updateMaxMin(&pmm->Isum, meter[id].meter.Isum);
	pmm->fr += updateMaxMin(&pmm->Temp, meter[id].meter.Temp);
	
	return changeF;
}

int maxMinPower(int id) {
	int i, changeF=0;
	MAXMIN *pmm;

	if (id < 0 || id >= METER_CH_COUNT)
		return 0;
	pmm = &meter[id].maxmin;

	if (meter[id].cntl.online3 < 5) return 0;
	
	for (i=0; i<4; i++) {
		pmm->fr += updateMaxMin(&pmm->P[i], meter[id].meter.P[i]);
		pmm->fr += updateMaxMin(&pmm->Q[i], meter[id].meter.Q[i]);
		pmm->fr += updateMaxMin(&pmm->S[i], meter[id].meter.S[i]);
		pmm->fr += updateMaxMin(&pmm->PF[i], meter[id].meter.PF[i]);
	}	
	return changeF;	
}

int maxMinTHD(int id) {
	int i, changeF=0;
	MAXMIN *pmm;

	if (id < 0 || id >= METER_CH_COUNT)
		return 0;
	pmm = &meter[id].maxmin;

	if (meter[id].cntl.online3 < 5) return 0;

#ifdef	VFRMS
	for (i=0; i<3; i++) {	
		pmm->fr += updateMaxMin(&pmm->THD_U[i], meter[id].meter.THD_U[i]);
		pmm->fr += updateMaxMin(&pmm->THD_Upp[i], meter[id].meter.THD_Upp[i]);		
		pmm->fr += updateMaxMin(&pmm->THD_I[i], meter[id].meter.THD_I[i]);		
	}
#else
	for (i=0; i<4; i++) {
		pmm->fr += updateMaxMin(&pmm->THD_U[i], meter[id].meter.THD_U[i]);
		pmm->fr += updateMaxMin(&pmm->THD_Upp[i], meter[id].meter.THD_Upp[i]);		
		pmm->fr += updateMaxMin(&pmm->THD_I[i], meter[id].meter.THD_I[i]);		
	}
#endif
}


const float hmLimit[] = {
	2,	// 2
	5,	// 3
	1,	// 4
	6,	// 5
	0.5,// 6
	5,	// 7
	0.5,// 8
	1.5,// 9
	0.5,// 10
	3.5,// 11
	0.5,// 12
	3,	// 13
	0.5,// 14
	0.5,// 15
	0.5,// 16
	2,	// 17
	0.5,// 18
	1.5,// 19
	0.5,// 20
	0.5,// 21
	0.5,// 22
	1.5,// 23
	0.5,// 24
};

int checkHmLimit(float *pmv) {
	int i;
	
	for (i=2; i<25; i++) {
		if (pmv[i] > hmLimit[i]) {
			return 1;
		}
	}
	
	return 0;
}

typedef struct {
	//
	// Transient 
	//	
	int	action, st, lastVal[3], rocLevel;
	int32_t peakLevel, absval[3], max[3];
	int holdT, mask, capF, mode;	//, hfIx, hfCnt, lfIx, lfCnt, initF, ;
	float rscale;
	uint64_t ts1, ts2;
} TS_CNTL;

TS_CNTL	tvCntl, tcCntl;
PQ_EVENT_INFO eTrV, eTrC;

float scaleVWave(int raw) {
	return raw*tvCntl.rscale;
}

float scaleCWave(int raw) {
	return raw*tcCntl.rscale;
}

// 과도한 Transient Trigger 막기 위해 roc limit는 3~4%(90 ~ 120%)가 적당하며, holdOff Time은 200ms로 한다
void initTransientTrigger(int id) {
	TS_CNTL *ptvc = &tvCntl;
	TS_CNTL *ptcc = &tcCntl;	
	int normraw;	// overflow 조심해야 ....
	float rev_ptratio = (float)db.pt[id].PT2/db.pt[id].PT1;
	float ptratio = (float)db.pt[id].PT1/db.pt[id].PT2;
		
	// rms 단위로 peaklevel 계산하고, peak levelpeak 전압은 계측된값에 sqrt(2)를 곱한다 
	normraw = (WAVE_MAX/V_FULL)*(1<<meter[id].cntl.pga_vgain)*(db.pt[id].vnorm*rev_ptratio);	
	ptvc->peakLevel = (meter[id].transient[0].level < 120) ? 0 : normraw*(meter[id].transient[0].level/100.);	
	ptvc->rocLevel  = (meter[id].transient[0].fastChange == 0) ? WAVE_MAX : normraw*(meter[id].transient[0].fastChange/100.*31.25);
	ptvc->rscale    = V_FULL/WAVE_MAX*SQRT_2*ptratio;
	ptvc->holdT     = meter[id].transient[0].holdOff;	// msec
	ptvc->mode      = 0;
	ptvc->action    = meter[id].transient[0].action;
	
	// Current
	switch (db.ct[id].CT2) {
	case CT_5A:
#if 1
		normraw = WAVE_MAX/I_FULL_5AN * (1<<meter[id].cntl.pga_igain)*CT_INORM_A(id) * (5/db.ct[id].CT1);
		ptcc->rscale    = I_FULL_5AN  / WAVE_MAX*SQRT_2*db.ct[id].CT1/5;		// peak(DC)로 환산			
#else
		if (getHwVersion() == 0) {
			normraw = WAVE_MAX/I_FULL_5A * (1<<meter[id].cntl.pga_igain)*CT_INORM_A(id) * (5/db.ct[id].CT1);
			ptcc->rscale    = I_FULL_5A  / WAVE_MAX*SQRT_2*db.ct[id].CT1/5;		// peak(DC)로 환산
		}
		else {
			normraw = WAVE_MAX/I_FULL_5AN * (1<<meter[id].cntl.pga_igain)*CT_INORM_A(id) * (5/db.ct[id].CT1);
			ptcc->rscale    = I_FULL_5AN  / WAVE_MAX*SQRT_2*db.ct[id].CT1/5;		// peak(DC)로 환산			
		}
#endif
		break;
	
	case CT_100mA:
	case CT_333mV:
		normraw = WAVE_MAX/I_FULL_100mA * (1<<meter[id].cntl.pga_igain)*CT_INORM_A(id) * (100/db.ct[id].CT1);
		ptcc->rscale    = I_FULL_100mA / WAVE_MAX*SQRT_2*db.ct[id].CT1/100;	// peak(DC)로 환산
		break;
	}
	
	ptcc->peakLevel = (meter[id].transient[1].level < 120) ? 0 : normraw*(meter[id].transient[1].level/100.);
	if (ptcc->peakLevel > WAVE_MAX) ptcc->peakLevel = WAVE_MAX;
	ptcc->rocLevel  = (meter[id].transient[1].fastChange == 0) ? WAVE_MAX : normraw*(meter[id].transient[1].fastChange/100.*31.25);
	ptcc->holdT     = meter[id].transient[1].holdOff;	// msec
	ptcc->mode      = 1;
	ptcc->action    = meter[id].transient[1].action;
	
	printf("[U peak level=%d, roc level=%d, holdT=%d, action=%d]\n", ptvc->peakLevel, ptvc->rocLevel, ptvc->holdT, ptvc->action);
	printf("[I peak level=%d, roc level=%d, holdT=%d, action=%d]\n", ptcc->peakLevel, ptcc->rocLevel, ptcc->holdT, ptcc->action);
}

//#define	L_HF_PRE	400
//#define	L_HF_POST	1200
#define	L_HF_PRE	800
#define	L_HF_POST	2400

#define	L_LF_PRE	200
#define	L_LF_POST	1400

void getTrgFileName(char *title, uint64_t ts, char *buf) {
	struct tm ltm;
	uint32_t t = ts/1000, ms=ts%1000;

	uLocalTime(&t, &ltm);
	sprintf(buf, "%s%04d%02d%02dT%02d%02d%02d_%03d.d", 
		title, ltm.tm_year, ltm.tm_mon, ltm.tm_mday, ltm.tm_hour, ltm.tm_min, ltm.tm_sec, ms);	
}


// event 발생 위치가 pprev와 pcurr 사이 
int wavePreCaptureLF(int id, WAVE_WINDOW_BLK *pblk, WAVE_LF_CAP *pCap, PQ_EVT_Q *pqE) {
	int k, j, ev_rix, pos_ev, pre_cyc, post_cyc, spc, pre_samp, post_samp, count, g, win_off, gi, ri;
	int32_t *dat;
	WAVE_WINDOW *pw;
	FS_MSG fsmsg;
	char path[64];

	/* pre/post trigger 설정(cycle) — rcrd[0] 레지스터(6746/6747). 미설정 시 기본, 합 30 클램프(방어). */
	pre_cyc  = meter[id].rcrd[0].pre;
	post_cyc = meter[id].rcrd[0].post;
	if (pre_cyc <= 0 && post_cyc <= 0) { pre_cyc = DEF_PRE_CYC; post_cyc = DEF_POST_CYC; }
	if (pre_cyc < 0) pre_cyc = 0;
	if (post_cyc < 0) post_cyc = 0;
	if (pre_cyc + post_cyc > 30) { post_cyc = 30 - pre_cyc; if (post_cyc < 0) { pre_cyc = 30; post_cyc = 0; } }

	spc = 8000 / FREQ_HZ(db.freq);			/* samples/cycle (60Hz→133, 50Hz→160) */
	pre_samp  = pre_cyc * spc;
	post_samp = post_cyc * spc;
	count = pre_samp + post_samp;
	if (count > N_LFCAP) count = N_LFCAP;
	if (count <= 0) return -1;

	/* 이벤트 T를 담은 윈도우를 링에서 찾는다(ts 기준, 200ms 윈도우) */
	ev_rix = -1;
	for (k = 0; k < N_WAVE_WIN; k++) {
		if (pqE->Ts >= pblk->ww[k].ts && pqE->Ts < pblk->ww[k].ts + 200) { ev_rix = k; break; }
	}
	if (ev_rix < 0) {
		printf("&&& wavePreCaptureLF: event window not found (T=%lld)\n", pqE->Ts);
		return -1;
	}
	pos_ev = (int)(((int64_t)pqE->Ts - (int64_t)pblk->ww[ev_rix].ts) / 0.125);
	if (pos_ev < 0) pos_ev = 0; else if (pos_ev >= L_LFWVWIN) pos_ev = L_LFWVWIN - 1;

	pCap->ts = pqE->Ts;
	pCap->pos = (uint16_t)pre_samp;			/* 캡처 내 트리거 위치 */
	pCap->mask = pqE->mask;
	pCap->scale  = meter[id].cntl.vscale;
	pCap->iscale = meter[id].cntl.iscale;
	pCap->srate = 8000;
	pCap->ver = 2;							/* V+I + 가변길이(count) */
	pCap->count = (uint16_t)count;

	/* dense 저장: lW/lI 영역을 flat int32[6*N_LFCAP]로 보고 V[3*count]+I[3*count] 밀집기록.
	   샘플 k의 글로벌 인덱스 g(이벤트윈도우 기준)=pos_ev-pre_samp+k → 윈도우/샘플 매핑. */
	dat = &pCap->lW[0][0];
	for (k = 0; k < count; k++) {
		g = pos_ev - pre_samp + k;
		win_off = (g >= 0) ? (g / L_LFWVWIN) : -(((-g) + L_LFWVWIN - 1) / L_LFWVWIN);	/* floor */
		gi = g - win_off * L_LFWVWIN;		/* [0, L_LFWVWIN) */
		ri = ((ev_rix + win_off) % N_WAVE_WIN + N_WAVE_WIN) % N_WAVE_WIN;
		pw = &pblk->ww[ri];
		for (j = 0; j < 3; j++) {
			dat[j * count + k]             = pw->lU.w[j][gi];	/* 전압 */
			dat[3 * count + j * count + k] = pw->lI.w[j][gi];	/* 전류 */
		}
	}

	/* FS_Task 쓰기(헤더 + dense 데이터, 가변 크기) */
	if (pqE->eType == E_SAG)        { strcpy(path, TRG_PQ_DIR DIRSEP "WSAG_"); }
	else if (pqE->eType == E_SWELL) { strcpy(path, TRG_PQ_DIR DIRSEP "WSWL_"); }
	else if (pqE->eType == E_OC)    { strcpy(path, TRG_PQ_DIR DIRSEP "WOC_"); }
	else if (pqE->eType == E_sINTR || pqE->eType == E_lINTR) { strcpy(path, TRG_PQ_DIR DIRSEP "WINT_"); }
	else return 0;

	getTrgFileName(path, pqE->Ts, fsmsg.fname);
	strcpy(fsmsg.mode, "wb");
	fsmsg.pbuf = pCap;
	fsmsg.size = (int)((uint8_t*)dat - (uint8_t*)pCap) + 6 * count * (int)sizeof(int32_t);	/* 헤더 + V+I dense */
	putFsQ(&fsmsg);
	printf("wavePreCaptureLF: %s (count=%d, pre=%dc post=%dc)\n", fsmsg.fname, count, pre_cyc, post_cyc);
	return 0;
}

// npre: # of pre sample(400/200)
// n : window length(6400/1600)
// pprev(6400) | pcur(6400) | pnext(6400)

void waveCaptureHF(int id, int i, WAVE_WINDOW *pcur, WAVE_WINDOW *pprev, WAVE_WINDOW *pnext, WAVE_HF_CAP *pCap, int mode) {
	int j, cnt, dx, sx, ix, n; 			
	int npre, npost, nwin;
	WAVE_PHASE_HF *psrc;
	
	// 이벤트 발생 시점을 기준으로 pre, post sample data 복사한다 
	//  pre trigger sample data가 prev, current buffer에 분산되있다
	npre  = L_HF_PRE;
	npost = L_HF_POST;
	nwin  = L_HFWVWIN;
	
	pCap->pos = i;
	pCap->srate = 32000;
	pCap->mask = 0;
	pCap->scale = meter[id].cntl.vscale;
		
	ix = i-npre; 			
	if (ix < 0) {
		// i = 100, ix=100-800=-700
		// 이전 wave buffer 에서 복사
		dx = 0;		
		sx = nwin + ix;		// 6400 - 700 = 5700
		cnt = -ix;				// 700
	
		psrc = (WAVE_PHASE_HF *)((mode == 0) ? &pprev->hU : &pprev->hI);		
		for (n=cnt*sizeof(int), j=0; j<3; j++) {
			memcpy(&pCap->hD[j][dx], &psrc->w[j][sx], n);	//memcpy(&pCap->hI[j][dx], &pprev->hI[j][sx], n);
		}
		dx += cnt;
		
		// 현재 wave buffer에서 복사				
		sx = 0;		
		cnt = npre - cnt;	// 800 - 700 = 100
		psrc = (WAVE_PHASE_HF *)((mode == 0) ? &pcur->hU : &pcur->hI);		
		for (n=cnt*sizeof(int), j=0; j<3; j++) {
			memcpy(&pCap->hD[j][dx], &psrc->w[j][sx], n);	//memcpy(&pCap->hI[j][dx], &pcur->hI[j][sx], n);
		}		
		dx += cnt;
	}
	//  pretrigger sample data가 현재 buffer에 있다
	else {
		dx = 0;
		sx = ix;
		cnt = npre;
		psrc = (WAVE_PHASE_HF *)((mode == 0) ? &pcur->hU : &pcur->hI);	
		for (n=cnt*sizeof(int), j=0; j<3; j++) {
			memcpy(&pCap->hD[j][dx], &psrc->w[j][sx], n);	//memcpy(&pCap->hI[j][dx], &pcur->hI[j][sx], n);
		}
		dx += cnt;
	}	
	
	// post trigger sample data가 current, next buffer에 분산되 있다
	// i = 6000, ix=6000+2400=8400
	ix = i + npost;	
	if (ix > nwin) {
		sx = i;	
		cnt = nwin - i;	// 6400-6000=400
		psrc = (WAVE_PHASE_HF *)((mode == 0) ? &pcur->hU : &pcur->hI);			
		for (n=cnt*sizeof(int), j=0; j<3; j++) {
			memcpy(&pCap->hD[j][dx], &psrc->w[j][sx], n);	//memcpy(&pCap->hI[j][dx], &pcur->hI[j][sx], n);
		}
		dx += cnt;
		
		sx = 0;
		cnt = npost-cnt;	// 2400-400=2000		
		psrc = (WAVE_PHASE_HF *)((mode == 0) ? &pnext->hU : &pnext->hI);	
		for (n=cnt*sizeof(int), j=0; j<3; j++) {
			memcpy(&pCap->hD[j][dx], &psrc->w[j][sx], n);	//memcpy(&pCap->hI[j][dx], &pnext->hI[j][sx], n);
		}		
		dx += cnt;
	}
	else {
		sx = i;
		cnt = npost;
		psrc = (WAVE_PHASE_HF *)((mode == 0) ? &pcur->hU : &pcur->hI);	
		for (n=cnt*sizeof(int), j=0; j<3; j++) {
			memcpy(&pCap->hD[j][dx], &psrc->w[j][sx], n);	//memcpy(&pCap->hI[j][dx], &pcur->hI[j][sx], n);
		}
	}
	
#ifdef _Transient_LF_Cap	
	//
	// Low Freq. Capture
	//
	npre  = L_LF_PRE;
	npost = L_LF_POST;
	nwin  = L_LFWVWIN;	
	
	i = i/4;	// down sampling 고려
	ix = i-npre; 			
	if (ix < 0) {
		// 이전 wave buffer 에서 복사
		dx = 0;		
		sx = nwin + ix;		
		cnt = -ix;
		
		for (n=cnt*sizeof(int), j=0; j<3; j++) {
			memcpy(&pCap->lU[j][dx], &pprev->lU[j][sx], n);
		}
		dx += cnt;
		
		// 현재 wave buffer에서 복사				
		sx = 0;		
		cnt = npre - cnt;
		for (n=cnt*sizeof(int), j=0; j<3; j++) {
			memcpy(&pCap->lU[j][dx], &pcur->lU[j][sx], n);
		}		
		dx += cnt;
	}
	//  pretrigger sample data가 현재 buffer에 있다
	else {
		dx = 0;
		sx = ix;
		cnt = npre;
		for (n=cnt*sizeof(int), j=0; j<3; j++) {
			memcpy(&pCap->lU[j][dx], &pcur->lU[j][sx], n);
		}
		dx += cnt;
	}	
	
	// post trigger sample data가 current, next buffer에 분산되 있다
	ix = i + npost;
	if (ix > nwin) {
		sx = i;
		cnt = nwin - i;
		for (n=cnt*sizeof(int), j=0; j<3; j++) {
			memcpy(&pCap->lU[j][dx], &pcur->lU[j][sx], n);
		}
		dx += cnt;
		
		sx = 0;
		cnt = npost-cnt;		
		for (n=cnt*sizeof(int), j=0; j<3; j++) {
			memcpy(&pCap->lU[j][dx], &pnext->lU[j][sx], n);
		}		
		dx += cnt;
	}
	else {
		sx = i;
		cnt = npost;
		for (n=cnt*sizeof(int), j=0; j<3; j++) {
			memcpy(&pCap->lU[j][dx], &pcur->lU[j][sx], n);
		}
	}
#endif	
}

int TransientEvent(int id, WAVE_WINDOW *pww, int bx, TS_CNTL *ptrg, int mode) {
	int i, j, ph, ix, cnt, *pbuf;
	int trType=0, res=0, detect, etype=0;
	WAVE_WINDOW	*pcur, *pprev, *pnext;
	WAVE_PHASE_HF *wph;
	int 	fchgCount[3];	// fastChangeEvent Count
	FS_MSG	fsmsg;
	char path[64];
		
	pnext = &pww[bx];
	pcur  = &pww[(bx+2)%3];		
	pprev = &pww[(bx+1)%3];
		
	// disable 조건 검사(peak level, online)
	if (meter[id].cntl.online == 0 || ptrg->action == 0 || ptrg->peakLevel == 0) {
		return res;
	}
	
	wph = (mode == 0) ? &pcur->hU : &pcur->hI;
	
	// roc 계산 위한 초기값 복사 
	for (ph=0; ph<3; ph++) {
		ptrg->lastVal[ph] = wph->w[ph][0];
	}

	i = 1;	// 1부터 비교
	// 10/12 cycle 동안 수집된 데이터에 대해 transient 검사한다 	
	// 2025-3-20, WaveCapture가 연속적이지 않은 경우 이벤트 발생할 수 있으므로 2회연속 발생시 처리한다
	memset(fchgCount, 0, sizeof(fchgCount));
	
	while (i<L_HFWVWIN) {		
		for (detect=0, ph=0; ph<3; ph++) {			
			ptrg->absval[ph] = abs(wph->w[ph][i]);
			
			etype = 0;
			if (ptrg->absval[ph] > ptrg->peakLevel) {
				// 25-08-13 jskim : rms 값이 peak값보다 클경우(transient가 아닌 고전압 또는 설정오류)
				if((mode == 0 && meter[id].meter.U[ph] < ptrg->peakLevel) ||(mode == 1 && meter[id].meter.I[ph] < ptrg->peakLevel))
					etype = 1;
			}
			else if (abs(wph->w[ph][i]-ptrg->lastVal[ph]) > ptrg->rocLevel) {				
				etype = 2;
			}
			// Test Mode for Volt
			else if (mode == 0 && meter[id].cntl.TrVTrg) {
				etype = 3;
			}
			// Test Mode for Current
			else if (mode != 0 && meter[id].cntl.TrCTrg) {				
				etype = 4;
			}	
			
			switch (etype){
			case 2:
				// 2025-3-20, WaveCapture가 연속적이지 않은 경우 이벤트 발생할 수 있으므로 3회연속 발생시 처리한다
				if (++fchgCount[ph] >= 3) {
					//printf("FastChange TransientEvent(%d, %d)\n", ph, etype);
					detect |= (1<<ph);				
				}				
				break;
			case 1:
			case 3:
			case 4:
				fchgCount[ph] = 0;
				printf("TransientEvent(%d, %d)\n", ph, etype);
				detect |= (1<<ph);				
				break;
			}
			
			ptrg->lastVal[ph] = wph->w[ph][i];	// last <- new value
		}		
			
		// 레벨 검사 
		// 3상중에 하나라도 발생하면 ON, HoldTimer 가동
		if (ptrg->st == 0) {							
			// level 검출
			// 32k sample : -20us ~ 60us
			// 8k  sample : 발생전 1 cycle, 발생 후 15 cycle 저장
			if (detect) {			
				printf(">>> TrE(%d): ix=%d, phase=%x, Flag=%d\n", mode, i, detect, meter[id].cntl.TrVTrg || meter[id].cntl.TrCTrg);								
				if (mode == 0) meter[id].cntl.TrVTrg = 0;
				else 	meter[id].cntl.TrCTrg = 0;
				
				ptrg->st = 1;
				ptrg->ts1 = ptrg->ts2 = sysTick64;
				ptrg->mask = detect;
				for (ph=0; ph<3; ph++) {
					ptrg->max[ph] = ptrg->absval[ph];
				}
								
				// wave capture
				if (ptrg->action == 2) {
					wbCap[id].ts = sysTick64;
					waveCaptureHF(id, i, pcur, pprev, pnext, &wbCap[id], mode);				
					res = ptrg->capF = 1;				
				}			
			}
		}
		else if (ptrg->st == 1) {	
			// holdOff Timer 갱신
			if (detect) {
				ptrg->mask |= detect;
				for (ph=0; ph<3; ph++) {
					if (ptrg->max[ph] < ptrg->absval[ph]) ptrg->max[ph] = ptrg->absval[ph];
				}
				ptrg->ts2 = sysTick64;	
			}
			// holdTimer 기간동안 데이타 skip 한다 
			else if ((sysTick64-ptrg->ts2) > ptrg->holdT) {
				ptrg->st = 0;				
				
				// event list에 추가할지 ???
				if (mode == 0) {
					meter[id].pqEvtCnt.tvc++;
					
					eTrV.type = E_TrV;
					eTrV.mask = ptrg->mask;
					eTrV.startTs = ptrg->ts1;
					eTrV.endTs   = ptrg->ts2;
					for (ph=0; ph<3; ph++) eTrV.Val[ph] = ptrg->max[ph];
					pushEvent(id, &eTrV);	
					printf(">>> EoTrV(%d): %d\n", mode, i);
				}
				else {
					meter[id].pqEvtCnt.tcc++;
					
					eTrC.type = E_TrC;
					eTrC.mask = ptrg->mask;
					eTrC.startTs = ptrg->ts1;
					eTrC.endTs   = ptrg->ts2;
					for (ph=0; ph<3; ph++) eTrC.Val[ph] = ptrg->max[ph];
					pushEvent(id, &eTrC);	
					printf(">>> EoTrC(%d): %d\n", mode, i);
				}				
			}
		}				
		i++;
	}
	
	if (ptrg->capF) {
		if (id < 0 || id >= METER_CH_COUNT)
			return res;
		if (mode == 0)
			strcpy(path, TRG_TRANSIENT_DIR DIRSEP "WTV_");
		else
			strcpy(path, TRG_TRANSIENT_DIR DIRSEP "WTC_");
		getTrgFileName(path, ptrg->ts1, fsmsg.fname);		
		strcpy(fsmsg.mode, "wb");
		fsmsg.pbuf = &wbCap[id];
		fsmsg.size = sizeof(WAVE_HF_CAP);
		putFsQ(&fsmsg);
		
		ptrg->capF = 0;
		printf("Capture Transient Event: %s\n", fsmsg.fname);			
	}
	
	return res;
}
//// transient 발생하면 전후 5-6 cycle 분량의 wave capture 한다
//// 이벤트 리스트에 추가 (???)
//// 5~6 cycle 쓸때 걸리는 시간 : 100ms 이하이나 많이 걸릴때도 있다 (500ms)
//int TransientVoltage(WAVE_WINDOW *pww, int bx, TS_CNTL *ptrg) {
//	int i, j, ph, ix, cnt, *pbuf;
//	int trType=0, res=0, detect;
//	WAVE_WINDOW	*pcur, *pprev, *pnext;
//	FS_MSG	fsmsg;
//	char path[64];
//		
//	pnext = &pww[bx];
//	pcur  = &pww[(bx+2)%3];		
//	pprev = &pww[(bx+1)%3];
//		
//	// disable 조건 검사(peak level, online)
//	if (meter[id].cntl.online == 0 || ptrg->action == 0 || ptrg->peakLevel == 0) {
//		return res;
//	}
//	
//	// roc 계산 위한 초기값 복사 
//	for (ph=0; ph<3; ph++) {
//		ptrg->lastVal[ph] = pcur->hU[ph][0];
//	}

//	i = 0;
//	// 10/12 cycle 동안 수집된 데이터에 대해 transient 검사한다 	
//	while (i<L_HFWVWIN) {		
//		for (detect=0, ph=0; ph<3; ph++) {
//			if (abs(pcur->hU[ph][i]) > ptrg->peakLevel || abs(pcur->hU[ph][i]-ptrg->lastVal[ph]) > ptrg->rocLevel) {				
//				detect = i;
//			}		
//			ptrg->lastVal[ph] = pcur->hU[ph][i];	// last <- new value
//		}		
//			
//		// 레벨 검사 
//		// 3상중에 하나라도 발생하면 ON, HoldTimer 가동
//		if (ptrg->st == 0) {							
//			// level 검출
//			// 32k sample : -20us ~ 60us
//			// 8k  sample : 발생전 1 cycle, 발생 후 15 cycle 저장
//			if (detect) {			
//				printf(">>> TrV: ix=%d\n", i);				
//				
//				ptrg->st = 1;
//				// 발생시간
//				ptrg->timer = ptrg->holdT;
//				ptrg->ts1 = ptrg->ts2 = sysTick64;
//				
//				// wave capture
//				if (ptrg->action == 2) {
//					wbCap.ts = sysTick64;
//					waveCaptureHF(i, pcur, pprev, pnext, &wbCap, 0);				
//					res = ptrg->capF = 1;				
//				}
//				// event list에 추가할지 ???
//				meter[id].pqEvtCnt.tvc++;
//			}
//		}
//		else if (ptrg->st == 1) {	
//			// holdOff Timer 갱신
//			if (detect) {
//				ptrg->ts2 = sysTick64;	
//			}
//			// holdTimer 기간동안 데이타 skip 한다 
//			else if ((sysTick64-ptrg->ts2) > ptrg->holdT) {
//				ptrg->st = 0;
//				printf(">>> EoTrV: %d\n", i);
//			}
//		}				
//		i++;
//	}
//	
//	if (ptrg->capF) {					
//		strcpy(path, "\\Trg_TVC\\WTV_");		
//		getTrgFileName(path, ptrg->ts1, fsmsg.fname);
//		
//		strcpy(fsmsg.mode, "wb");
//		fsmsg.pbuf = &wbCap;
//		fsmsg.size = sizeof(wbCap);
//		putFsQ(&fsmsg);
//		
//		ptrg->capF = 0;
//		printf("Capture Transient Voltage: %s\n", fsmsg.fname);			
//	}
//	
//	return res;
//}

//int TransientCurrent(WAVE_WINDOW *pww, int bx, TS_CNTL *ptrg) {
//	int i, j, ph, ix, cnt, *pbuf;
//	int trType=0, res=0, detect;
//	WAVE_WINDOW	*pcur, *pprev, *pnext;
//	FS_MSG	fsmsg;
//	char path[64];
//		
//	pnext = &pww[bx];
//	pcur  = &pww[(bx+2)%3];		
//	pprev = &pww[(bx+1)%3];
//		
//	// disable 조건 검사(peak level, online)
//	if (meter[id].cntl.online == 0 || ptrg->action == 0 || ptrg->peakLevel == 0) {
//		return res;
//	}
//	
//	for (ph=0; ph<3; ph++) {
//		ptrg->lastVal[ph] = pcur->hI[ph][0];
//	}

//	i = 0;
//	// 10/12 cycle 동안 수집된 데이터에 대해 transient 검사한다 	
//	while (i<L_HFWVWIN) {		
//		for (detect=0, ph=0; ph<3; ph++) {
//			if (abs(pcur->hI[ph][i]) > ptrg->peakLevel || abs(pcur->hI[ph][i]-ptrg->lastVal[ph]) > ptrg->rocLevel) {
//				detect = 1;
//			}		
//			ptrg->lastVal[ph] = pcur->hI[ph][i];	// last <- new value
//		}		
//			
//		// 레벨 검사 
//		// 3상중에 하나라도 발생하면 ON, HoldTimer 가동
//		if (ptrg->st == 0) {							
//			// level 검출
//			// 32k sample : -20us ~ 60us
//			// 8k  sample : 발생전 1 cycle, 발생 후 15 cycle 저장
//			if (detect) {			
//				ptrg->st = 1;
//				ptrg->timer = ptrg->holdT;
//				ptrg->ts1 = ptrg->ts2 = sysTick64;
//				
//				if (ptrg->action == 2) {
//					wbCap.ts = sysTick64;
//					waveCaptureHF(i, pcur, pprev, pnext, &wbCap, 1);				
//					ptrg->capF = 1;
//				}
//				//printf(">>> Capture: %d, %lld\n", i, ptrg->ts1);
//				meter[id].pqEvtCnt.tcc++;
//			}
//		}
//		else if (ptrg->st == 1) {						
//			// holdOff Timer 갱신
//			if (detect) {
//				ptrg->ts2 = sysTick64;
//			}
//			// holdTimer 기간동안 데이타 skip 한다 
//			else if ((sysTick64-ptrg->ts2) > ptrg->holdT) {
//				ptrg->st = 0;
//				printf(">>> EoTrC: %d\n", i);
//			}
//		}				
//		i++;
//	}
//	
//	if (ptrg->capF) {					
//		strcpy(path, "\\Trg_TVC\\WTC_");		
//		getTrgFileName(path, ptrg->ts1, fsmsg.fname);
//		
//		strcpy(fsmsg.mode, "wb");
//		fsmsg.pbuf = &wbCap;
//		fsmsg.size = sizeof(wbCap);
//		putFsQ(&fsmsg);
//		
//		ptrg->capF = 0;
//		printf("Capture Transient Current Event: %s\n", fsmsg.fname);			
//	}
//}




void rmDcOffset(WAVE_8K_BUF *pwb) {
	int i, j, n=1600, dcOs;
	float sum;
	
	for (i=0; i<3; i++) {
		for (sum=0, j=0; j<n; j++) {
			sum += pwb->U[i][j];
		}
		dcOs = sum / n;
		for (j=0; j<n; j++) {
			pwb->U[i][j] -= dcOs;
		}		
	}
	
	for (i=0; i<3; i++) {
		for (sum=0, j=0; j<n; j++) {
			sum += pwb->I[i][j];
		}
		dcOs = sum / n;
		for (j=0; j<n; j++) {
			pwb->I[i][j] -= dcOs;
		}		
	}	
}

// 8k sample을 16 bit로 변환한다 
// ADC Range: 67,107,786 -> 27bit
/* [파형 표시수정] GEMS7100 동일 방식: 160 표시점을 [ix..nWin-1] 전체 창(≈20사이클)에 균등 분산.
   기존 dx+=2(320샘플=2.4사이클 촘촘)는 단일샘플 글리치를 확대 노출했음. 넓게 펼치면 희석돼 안 보임
   (동시에 dx 상한 클램프로 OOB도 제거). */
static int waveDispIndex(int ix, int i, int nPts, int nWin)
{
	if (nPts <= 1) return (ix < nWin) ? ix : (nWin - 1);
	if (ix >= nWin - 1) return nWin - 1;
	return ix + (i * (nWin - 1 - ix)) / (nPts - 1);
}
/* [표시 줌] 화면에 펼칠 소스 샘플수(1사이클≈80샘플). 전체 1600(20사이클)은 너무 촘촘해 확인 곤란,
   ÷2(320=2.4사이클)는 단일글리치 확대. 640≈8사이클이 균형. 값 조정으로 줌 튜닝. */
#define WVDISP_SPAN 320

void copyModbusWaveData(int id) {
	/* wvblk.ix는 Wave_Task가 '지금 채우는 중'인 버퍼를 가리킴(채운 뒤 전진).
	   그 버퍼(ww[ix])를 읽으면 덮어쓰기와 겹쳐 torn read(파형 seam→허위 고조파).
	   → 최근 완료된 버퍼 ww[ix-1]을 읽는다(ww[N_WAVE_WIN] 링). */
	int rix = wvblk[id].ix + N_WAVE_WIN - 1;
	WAVE_WINDOW *pww;
	WAVE_PHASE_LF *wv, *wi;
	int i, j, k, prev, ix=0, dx, nwin;
	float vscl[3], iscl[3];
	int vz, vpt;

	if (rix >= N_WAVE_WIN) rix -= N_WAVE_WIN;
	pww = &wvblk[id].ww[rix];

	// scale이 작으면 계단파로 보이는 문제 있다
	for (j=0; j<3; j++) {
		uGainSel(id, j, &vz, &vpt);	/* 슬롯별 입력상(Z)·PT2 — writeGainU 와 같은 칸 */
		vscl[j] = (1 + (pcal->vgain[id][j][vz][vpt]/134217728.)) * meter[id].cntl.wv_vscale * sqrt(2);
		iscl[j] = (1 + (pcal->igain[id][j]/134217728.)) * meter[id].cntl.wv_iscale * sqrt(2);
	}
	
	// cycle 시작지점 검색
	//prev = pww->lU.w[0][0];
	wv = &pww->lU;	
	wi = &pww->lI;	
	prev = wv->w[0][0];
	
	for (i=1; i<1600; i++) {
		if (prev < 0 && wv->w[0][i] >= 0) {
			ix = i;
			break;
		}
		else {
			prev = wv->w[0][i];
		}
	}
	/* 표시 스팬 = ix부터 WVDISP_SPAN(≈8사이클)만 균등분산(1600 전체는 너무 촘촘). */
	nwin = ix + WVDISP_SPAN;
	if (nwin > L_LFWVWIN) nwin = L_LFWVWIN;
	// Modbus Wave영역으로 데이터 복사
	// 16bit로 Down Scale 위해 scale factor 곱한다
	if (db.pt[id].wiring == WM_3LL3CT || db.pt[id].wiring == WM_3LL2CT) {
		for (i=0; i<160; i++) { dx = waveDispIndex(ix, i, 160, nwin); meter[id].wv.U[0][i] =  wv->w[0][dx]*vscl[0]; }
		for (i=0; i<160; i++) { dx = waveDispIndex(ix, i, 160, nwin); meter[id].wv.U[1][i] = -wv->w[2][dx]*vscl[2]; }
		for (i=0; i<160; i++) { dx = waveDispIndex(ix, i, 160, nwin); meter[id].wv.U[2][i] =  wv->w[1][dx]*vscl[1]; }
	}
	else {
		for (i=0; i<160; i++) {
			dx = waveDispIndex(ix, i, 160, nwin);
			meter[id].wv.U[0][i] = wv->w[0][dx]*vscl[0];
			meter[id].wv.U[1][i] = wv->w[1][dx]*vscl[1];
			meter[id].wv.U[2][i] = wv->w[2][dx]*vscl[2];
		}
	}

	for (i=0; i<160; i++) {
		dx = waveDispIndex(ix, i, 160, nwin);
		meter[id].wv.I[0][i] = wi->w[0][dx]*iscl[0];
		meter[id].wv.I[1][i] = wi->w[1][dx]*iscl[1];
		meter[id].wv.I[2][i] = wi->w[2][dx]*iscl[2];
	}
	
	// 3P4W 이면 선간 전압파형 계산한다 
	if (db.pt[id].wiring == WM_3LN3CT) {
		// cal. Upp
		for (j=0; j<3; j++) {
			k = (j+1)%3;
			for (i=0; i<160; i++) meter[id].wv.Upp[j][i] = meter[id].wv.U[k][i] - meter[id].wv.U[j][i];
		}
	}
	else {
		for (j=0; j<3; j++) {
			for (i=0; i<160; i++) meter[id].wv.Upp[j][i] = meter[id].wv.U[j][i];
		}
	}
}

int __iabs(int val) {
	return (val < 0) ? -val : val;
}

int copyGUIWaveData(int id,int sel) {
	WAVE_WINDOW *pww = &wvblk[id].ww[wvblk[id].ix];
	WAVE_PHASE_HF *wv, *wi;
	WAVEFORM_GUI *pwvgui = &meter[id].cntl.wvGUI;
	int i, j, k, prev, ix=0, absVal;
	float vscl[3], iscl[3];
	int vz, vpt;
	
	// PICKUP_VOLT 이하 값은 표시하지 않는다 
	if (sel == 0 && meter[id].meter.U[0] == 0 && meter[id].meter.U[1] == 0 && meter[id].meter.U[2] == 0) {
		return -1;
	}
	else if (sel == 1 && meter[id].meter.Upp[0] == 0 && meter[id].meter.Upp[1] == 0 && meter[id].meter.Upp[2] == 0) {
		return -1;
	}
	else if (sel == 2 && meter[id].meter.I[0] == 0 && meter[id].meter.I[1] == 0 && meter[id].meter.I[2] == 0) {
		return -1;
	}
	
	for (j=0; j<3; j++) {
		uGainSel(id, j, &vz, &vpt);	/* 슬롯별 입력상(Z)·PT2 — writeGainU 와 같은 칸 */
		vscl[j] = (1 + (pcal->vgain[id][j][vz][vpt]/134217728.)) * meter[id].cntl.wv_vscale * sqrt(2);
		iscl[j] = (1 + (pcal->igain[id][j]/134217728.)) * meter[id].cntl.wv_iscale * sqrt(2);
	}
	
	// cycle 시작지점 검색, increment를 1로 하면 glitch에 영향 받는다 
	wv = &pww->hU;
	wi = &pww->hI;
	prev = wv->w[0][0];
	//prev = pww->hU[0][0];
	for (i=1; i<640; i+=5) {
		if (prev < 0 && wv->w[0][i] > 0) {
			//printf("copyGUIWaveData, p=%d, n=%d, n-1=%d, i=%d\n", prev, pww->hU[0][i], pww->hU[0][i-10], i);
			ix = i;
			break;
		}
		else {
			prev = wv->w[0][i];
		}
	}	
	
	// 
	// vscale = (V_FULL/RMS_MAX)*(db.pt[id].PT1/db.pt[id].PT2)/4;
	// GUI Wave영역으로 데이터 복사
	if (sel == 0 || sel == 1) {
		if (db.pt[id].wiring == WM_3LL3CT || db.pt[id].wiring == WM_3LL2CT) {
			pwvgui->Umax[0] = pwvgui->Umax[1] = pwvgui->Umax[2] = 0;
		
			j = 0;
			k = ix;			
			for (i=0; i<640; i++, k++) {		
				pwvgui->U[j].ph[i] = wv->w[j][k]*vscl[j];
				absVal = __iabs(pwvgui->U[j].ph[i]);
				if (pwvgui->Umax[j] < absVal) pwvgui->Umax[j] = absVal;			
			}			
			
			j = 1;
			k = ix;
			for (i=0; i<640; i++, k++) {		
				pwvgui->U[j].ph[i] = -(wv->w[2][k]*vscl[2]);
				absVal = __iabs(pwvgui->U[j].ph[i]);
				if (pwvgui->Umax[j] < absVal) pwvgui->Umax[j] = absVal;			
			}							
			
			j = 2;
			k = ix;
			for (i=0; i<640; i++, k++) {		
				pwvgui->U[j].ph[i] = wv->w[1][k]*vscl[1];
				absVal = __iabs(pwvgui->U[j].ph[i]);
				if (pwvgui->Umax[j] < absVal) pwvgui->Umax[j] = absVal;			
			}																		
		}
		else {
			for (j=0; j<3; j++) {		
				k = ix;
				pwvgui->Umax[j] = 0;
				for (i=0; i<640; i++, k++) {		
					pwvgui->U[j].ph[i] = wv->w[j][k]*vscl[j];
					absVal = __iabs(pwvgui->U[j].ph[i]);
					if (pwvgui->Umax[j] < absVal) pwvgui->Umax[j] = absVal;			
				}					
			}	
		}
		
		if (sel == 1) {
			if (db.pt[id].wiring == WM_3LL3CT || db.pt[id].wiring == WM_3LL2CT) {
				// cal. Upp	
				for (j=0; j<3; j++) {				
					pwvgui->UppMax[j] = 0;
					for (i=0; i<640; i++) {		
						pwvgui->Upp[j].ph[i] = pwvgui->U[j].ph[i];
						if (pwvgui->UppMax[j] < __iabs(pwvgui->Upp[j].ph[i])) pwvgui->UppMax[j] = pwvgui->Upp[j].ph[i];
					}					
				}		
			}
			else {
				// cal. Upp	
				for (j=0; j<3; j++) {				
					k = (j+1)%3;
					pwvgui->UppMax[j] = 0;
					for (i=0; i<640; i++) {		
						pwvgui->Upp[j].ph[i] = pwvgui->U[k].ph[i] - pwvgui->U[j].ph[i];
						if (pwvgui->UppMax[j] < __iabs(pwvgui->Upp[j].ph[i])) pwvgui->UppMax[j] = pwvgui->Upp[j].ph[i];
					}					
				}					
			}
		}
	}
	
	
	if (sel == 2) {
		for (j=0; j<3; j++) {		
			k = ix;
			pwvgui->Imax[j] = 0;
			for (i=0; i<640; i++, k++) {		
				pwvgui->I[j].ph[i] = wi->w[j][k]*iscl[j];
				absVal = __iabs(pwvgui->I[j].ph[i]);			
				if (pwvgui->Imax[j] < absVal) pwvgui->Imax[j] = absVal;
			}					
		}	
	}
	
	if (sel == 0) {
		printf("MAX: U(%d,%d,%d)\n", pwvgui->Umax[0], pwvgui->Umax[1], pwvgui->Umax[2]);
	}	
	else if (sel == 1) {
		printf("MAX: U(%d,%d,%d), Upp(%d,%d,%d)\n", pwvgui->Umax[0], pwvgui->Umax[1], pwvgui->Umax[2], 
			pwvgui->UppMax[0], pwvgui->UppMax[1], pwvgui->UppMax[2]);
	}
	else if (sel == 2) {
		printf("MAX: I(%d,%d,%d)\n", pwvgui->Imax[0], pwvgui->Imax[1], pwvgui->Imax[2]);		
	}
	return 0;
}

// 32ksps 에서 사용한다 
// Dc Offset과  Copy 작업을 수행한다
int copyToWaveWindow(int id, WAVE_PGBUF *pwQ, WAVE_WINDOW *pww)
{
	int dx, i, j, sx, wr, res=0;	
	CNTL_DATA	*_pcntl = &meter[id].cntl;
	
	wr=pwQ->re;
	for (dx=0, i=0; i<(PG_BUF_CNT/2); i++) {
		int32_t *pwv;
		if (wr >= PG_BUF_CNT) wr = 0;	/* [안전] 링 랩 — wb[200..] OOB 방지 */
		pwv = pwQ->wb[wr++].buf;
		for (sx=0, j=0; j<16; j++) {					
			pww->hI.w[0][dx] = pwv[sx++];
			pww->hU.w[0][dx] = pwv[sx++];
			pww->hI.w[1][dx] = pwv[sx++];
			pww->hU.w[1][dx] = pwv[sx++];
			pww->hI.w[2][dx] = pwv[sx++];			
			pww->hU.w[2][dx] = pwv[sx++];
			dx++;
		}
	}			
	pww->ts = pwQ->ts;
	/* [파형 근본수정] re는 생산자(readWFB 알림)가 완성된 절반 시작(fr-100)으로 지정하므로
	   소비자는 갱신하지 않는다(과거 free-running re += 100은 알림 누락 시 re/fr 어긋나 torn 유발). */
	pwQ->halfFull = 0;
	
	for (i=0; i<3; i++) {
		pww->vrms[i] = _pcntl->U[i];
		pww->irms[i] = _pcntl->I[i];
	}
		
	return 0;
}

int copyToWaveWindowWithDcOffSet(int id, WAVE_PGBUF *pwQ, int hs, WAVE_WINDOW *pww) {
	int64_t sum[6]; 	
	int dx, i, j, sx, wr;
	int32_t *pwv;
	int res = 0, n;
	
	CNTL_DATA *pcntl = &meter[id].cntl;
	wr = pwQ->re;
	
	if (pcntl->calDcOs) {					
		memset(sum, 0, sizeof(sum));
		for (dx=0, i=0; i<400; i++) {
			pwv = pwQ->wb[wr++].buf;
			for (sx=0, j=0; j<16; j++) {					
				sum[0] += pwv[sx++];
				sum[1] += pwv[sx++];
				sum[2] += pwv[sx++];
				sum[3] += pwv[sx++];
				sum[4] += pwv[sx++];			
				sum[5] += pwv[sx++];
				dx++;
			}
		}				

		n = (hs) ? 6400 : 1600;		
		pcal->idcos[id][0] = -sum[0]/n;
		pcal->vdcos[id][0] = -sum[1]/n;
		pcal->idcos[id][1] = -sum[2]/n;
		pcal->vdcos[id][1] = -sum[3]/n;
		pcal->idcos[id][2] = -sum[4]/n;
		pcal->vdcos[id][2] = -sum[5]/n;	
		
		pcntl->calDcOs = 0;
		return 0;
	}
	else {
		for (dx=0, i=0; i<400; i++) {
			pwv = wQ[id].wb[wr++].buf;
			for (sx=0, j=0; j<16; j++) {					
				pww->hI.w[0][dx] = pwv[sx++] + pcal->idcos[id][0];
				pww->hU.w[0][dx] = pwv[sx++] + pcal->vdcos[id][0];
				pww->hI.w[1][dx] = pwv[sx++] + pcal->idcos[id][1];
				pww->hU.w[1][dx] = pwv[sx++] + pcal->vdcos[id][1];
				pww->hI.w[2][dx] = pwv[sx++] + pcal->idcos[id][2];			
				pww->hU.w[2][dx] = pwv[sx++] + pcal->vdcos[id][2];
				dx++;
			}
		}			
		res = 1;
	}
	
	pww->ts = pwQ->ts;
	//wQ[id].re = (wr >= PG_BUF_CNT) ? 0 : wr;
	
	for (i=0; i<3; i++) {
		pww->vrms[i] = pcntl->U[i];
		pww->irms[i] = pcntl->I[i];
	}
			
	return res;
}

// hs: high speed (32k)
void downSampling(WAVE_WINDOW *pww, int hs)
{
	int i, sx, inc;
	
	inc = (hs) ? 4 : 1;
	
	// 32k sample을 8k sample로 down sampling 한다 		
	// Down Sampling(32k to 8k)	// 6400 sample -> 1600 sample			
	for (sx=0, i=0; i<L_LFWVWIN; i++, sx+=inc) {
		pww->lI.w[0][i] = pww->hI.w[0][sx];
		pww->lU.w[0][i] = pww->hU.w[0][sx];
		pww->lI.w[1][i] = pww->hI.w[1][sx];
		pww->lU.w[1][i] = pww->hU.w[1][sx];
		pww->lI.w[2][i] = pww->hI.w[2][sx];
		pww->lU.w[2][i] = pww->hU.w[2][sx];
	}		
}



/* [26/11/20] FFT(THD·고조파) 공급 주기 고정. 종전: WV_QCAP off 라 200ms 창마다, FFT 가 끝나는 즉시 다음 창을
 *  공급 → FFT_Task 가 쉬지 않고 돎(주석상 CH1 9상 ~1.4s). 3s = IEC 61000-4-7 집계 단위, 웹 표시(5s)보다 짧음.
 *  fft_average 는 횟수 기반 평균이라 표본 수만 줄고 10분 값은 그대로. 0 이면 종전 동작 */
#define FFT_PERIOD_MS	3000u

int copyFftData(int id, WAVE_WINDOW *pww,	uint32_t *ptick_10s)
{
	static uint64_t fftLastTs[METER_CH_COUNT];	/* 채널별 마지막 공급 창 ts(ms) */

	// FFT task로 1600 sample을 공급한다
	// [THD ~2.6s화] 기존 10s 스로틀 제거 → FFT가 이전 소비 완료(fr==re)면 매 캡처(~2.6s)마다 공급.
	//   copyFftData는 Wave_Task 캡처 블록(~2.6s)에서만 호출되므로 자연히 캡처 주기로 갱신.
	/* 시각이 뒤로 가면(Set Time) 차이가 unsigned 로 커져 즉시 공급 → 멈춤 없음 */
	if (FFT_PERIOD_MS && (uint64_t)(pww->ts - fftLastTs[id]) < FFT_PERIOD_MS)
		return 0;
	if (wbFFT8k[id].fr == wbFFT8k[id].re) {
		fftLastTs[id] = pww->ts;
		*ptick_10s = sysTick10s;
		//printf("ts: %lld\n", pww->ts);
		// Copy wbCap8k to wbFFT8k
		memcpy(wbFFT8k[id].vrms, pww->vrms, sizeof(pww->vrms));
		memcpy(wbFFT8k[id].irms, pww->irms, sizeof(pww->irms));
		
		memcpy(wbFFT8k[id].I, &pww->lI, sizeof(wbFFT8k[id].I));
		memcpy(wbFFT8k[id].U, &pww->lU, sizeof(wbFFT8k[id].U));
		
		// 32k sample adc range : 67,107,786 
		// 8k  sample adc range : 74,518,668			
#ifdef _TEST_FUNC							
		if (initF == 0) {				
			// FFT 연산을 위해 10/12 cycle 데이터 필요하다
			for (i=0; i<1600; i++) {
				pSp->sample[i] = pww->hU[0][i]>>12;
			}					
		}					
#endif							
		
		wbFFT8k[id].fr++;					
		os_evt_set(0x1, tid_fft);
		return 1;
	}		
	else {
		return 0;
	}
}

// Meter_Scan Task로 부터 매 200ms 마다 호출된다
void Wave_Task(void *arg)
{
	int id, i, j, dx, sx, initF=0, bx, bF=0, wr, re, mask,cnt;
	int32_t *pwv;
	WAVE_WINDOW *pww;
	uint64_t Ts;
	uint32_t tick10s[METER_CH_COUNT];
//	int64_t sum[6]; 
	int64_t sum[7];
  uint32_t notificationValue;
#ifdef WV_QCAP
	int qcState = 0, qcSettle = 0, qcRetry = 0;	/* 0=idle 1=settle 2=verify/capture */
	uint32_t qcTick = 0;				/* notify(≈200ms) 카운트 */
#endif

	for (id=0; id<METER_CH_COUNT; id++) {
		tick10s[id] = sysTick10s;
	}
	_enableTaskMonitor(Tid_Wave, 50);

	while (1) {
#ifdef __FREERTOS
		xTaskNotifyWait(0, 0xFFFFFFFF, &notificationValue, portMAX_DELAY);
#else
      os_evt_wait_and(0x1, 0xffff);
#endif
		meter[0].cntl.wdtTbl[Tid_Wave].count++;
#ifdef WV_QCAP
		/* [Quiet Capture] CPU 워커 동시활동 + flash program/erase가 M0 readWFB를 오염 → 조용창에서만 조립.
		   idle 10틱(≈2s, 워커 정상·조립 스킵) → settle(워커 양보완료 + 진행중 flash 종료 대기)
		   → arm(flash감시 시작) 후 감시창 1개(≈200ms) 채움 → verify(그 창에 flash 활동 있었으면
		   폐기·재충전, 없으면 캡처). 파형/THD는 클린 캡처 때만 갱신(2~3s 주기면 충분). */
		qcTick++;
		if (qcState == 0) {						/* idle: 조립 스킵(dirty 창 무시) */
			/* [채널스케일] notify 주기=200ms/채널수 → idle·settle을 채널수 비례로 곱해
			   채널 무관하게 실시간 일정(idle~2s, settle~600ms) 유지. M2추가시 settle 창 축소로 찌그러지던 문제 해결. */
			if (qcTick >= 10 * ACTIVE_METER_CH_COUNT) { g_wfbQuiet = 1; qcSettle = 3 * ACTIVE_METER_CH_COUNT; qcState = 1; }
			continue;
		}
		if (qcState == 1) {						/* settle: 워커 양보완료 + 진행중 flash 종료 대기 */
			if (g_sdBusy) { g_sdBusy = 0; qcSettle = 3 * ACTIVE_METER_CH_COUNT; continue; }	/* flash 활동중 → 계속 대기 */
			if (--qcSettle > 0) continue;
			g_sdBusy = 0;						/* arm: 이제부터 flash 쓰기 감시 시작 */
			qcState = 2;
			continue;							/* 감시창 1개(≈200ms) 채움 */
		}
		if (qcState == 2) {						/* verify: 감시창에 flash program/erase 있었나 */
			if (g_sdBusy) {						/* 있었음 → 폐기·재충전 */
				g_sdBusy = 0;
				if (++qcRetry < 15) continue;	/* 최대 15회(≈3s)까지 클린 창 대기 */
			}
			qcRetry = 0;						/* 클린(또는 포기) → 아래 캡처 */
		}
#endif
		cnt = ACTIVE_METER_CH_COUNT;
		for (id=0; id<cnt; id++) {
			if (wQ[id].halfFull) {
				//printf("--> ready wave buffer full, id=%d, ix=%d, re=%d\n", id, wvblk[id].ix, wQ[id].re);
				// 10/12 cycle동안 수집한 wave data(32k:400 page, 8k: 100 page )를 
				// ring buffer에서 추출하여 wb32k buffer로 이동한다 
				// - 32k: 6400 sample = 400*16
				// -  8k: 1600 sample = 100*16
				bx = wvblk[id].ix;
				pww = &wvblk[id].ww[bx];				

				// 32k -> 6400sample(400 pg), 8k -> 1600 sample(100 pg)
				wr = copyToWaveWindow(id, &wQ[id], pww);

				// down sampleing
				downSampling(pww, wQ[id].hs);

				// copy fft data
				copyFftData(id, pww, &tick10s[id]);

				/* [파형 이벤트 캡처] ww[bx]=최신 완료. 이벤트+post 데이터가 링에 다 들어오면 캡처
				   (post는 rcrd[0].post cycle만큼 지연 후 확보). pre는 링(6윈도우=1200ms)에 남아있음. */
				{
					PQ_EVT_CAP_Q *evq = &meter[id].cntl.pqe.wQ;
					uint64_t newestEnd = wvblk[id].ww[bx].ts + 200;				/* 최신 완료 윈도우 끝(ms) */
					uint64_t oldestTs  = wvblk[id].ww[(bx+1)%N_WAVE_WIN].ts;		/* 링 최古(다음 덮어쓸 윈도우) */
					int post_ms = (meter[id].rcrd[0].post > 0 ? meter[id].rcrd[0].post : DEF_POST_CYC)
					              * 1000 / FREQ_HZ(db.freq);						/* post 소요 ms */
					int pre_ms  = (meter[id].rcrd[0].pre  > 0 ? meter[id].rcrd[0].pre  : DEF_PRE_CYC)
					              * 1000 / FREQ_HZ(db.freq);						/* pre 소요 ms */
					while (evq->fr != evq->re) {
						PQ_EVT_Q *ev = &evq->Q[evq->re];
						if (ev->Ts < oldestTs) {								/* 링에서 밀려남 → 폐기 */
							evq->re = (evq->re + 1) % 8;
						}
						else if (ev->Ts + post_ms < newestEnd) {				/* post 확보 */
							/* [naming 일관성] sag 분류중(sagSt==2)이면 인터럽션 판정(재태깅)을 기다렸다 기록
							   → 파형(W)·RMS(D) 접두어 일치. 단 pre-data가 링에서 밀려나기 직전이면 즉시 캡처. */
							if (meter[id].cntl.sagSt == 2 && ev->Ts > oldestTs + pre_ms + 200)
								break;
							wavePreCaptureLF(id, &wvblk[id], &wbCapLF[id], ev);
							evq->re = (evq->re + 1) % 8;
						}
						else break;											/* post 대기 */
					}
				}

				/* pww를 완전히 처리(캡처+다운샘플+FFT복사)한 뒤에 ix 전진.
				   ix를 먼저 올리면 copyModbusWaveData가 아직 downSampling(lU/lI) 중인
				   버퍼(ww[ix-1])를 읽어 torn read(파형 seam) 발생 → 처리 완료 후 전진. */
				if (++bx >= N_WAVE_WIN) {
					bx = 0;
					bF = 1;
				}
				wvblk[id].ix = bx;
			}
		}

#ifdef __FREERTOS
			if (tid_fft != 0)
            xTaskNotify(tid_fft, 0x1, eSetBits);
#else
//			os_evt_set(0x1, tid_fft);
#endif
#ifdef WV_QCAP
		g_wfbQuiet = 0;				/* 캡처 완료 → 워커 재개 */
		qcState = 0; qcTick = 0;	/* 다음 주기 대기 */
#endif
	}
}

float	makeRdData(float v, int i, int j) {
	float	val, val1;

	val1 = rand()%10;
	val = v+i+(val1/100) * j;

	return val;
}

void makeRandomData(void) {
	int	id, i,j,k, l;

	for(id=0; id<METER_CH_COUNT; id++) {
		meter[id].meter.utc = sysTick1s;
		meter[id].meter.Freq = makeRdData(60, 0,7);
		meter[id].meter.Temp = makeRdData(25, 0,7);
		for(i=0; i<3; i++) {
			meter[id].meter.U[i] = makeRdData(220, i,5);
			meter[id].meter.Upp[i] = makeRdData(380, i,5);
			meter[id].meter.I[i] = makeRdData(10, i,8);
			meter[id].meter.P[i] = makeRdData(2200*0.866+i*10, i,7);
			meter[id].meter.Q[i] = makeRdData(300*0.2588+i*10, i,7);
			meter[id].meter.S[i] = makeRdData(2200, i,6);
			meter[id].meter.PF[i] = makeRdData(85, i,6);
			meter[id].meter.dPF[i] = makeRdData(75, i,7);
			meter[id].meter.D[i] = makeRdData(95, i,7);
			meter[id].meter.Pangle[i] = makeRdData(67, i,7);
			meter[id].meter.UUndev[i] = makeRdData(25, i,7);
			meter[id].meter.UOvdev[i] = makeRdData(35, i,7);
			meter[id].meter.THD_U[i] = makeRdData(55, i,7);
			meter[id].meter.THD_Upp[i] = makeRdData(65, i,7);
			meter[id].meter.CF_U[i] = makeRdData(75, i,7);
			meter[id].meter.CF_Upp[i] = makeRdData(85, i,7);
			meter[id].meter.THD_I[i] = makeRdData(95, i,7);
			meter[id].meter.TDD_I[i] = makeRdData(105, i,7);
			meter[id].meter.KF_I[i] = makeRdData(115, i,7);
			meter[id].meter.CF_I[i] = makeRdData(125, i,7);
		}
		meter[id].meter.U[3] = (meter[id].meter.U[0] + meter[id].meter.U[1] + meter[id].meter.U[2])/3.;
		meter[id].meter.Upp[3] = (meter[id].meter.Upp[0] + meter[id].meter.Upp[1] + meter[id].meter.Upp[2])/3.;
		meter[id].meter.I[3] = (meter[id].meter.I[0] + meter[id].meter.I[1] + meter[id].meter.I[2])/3.;
		// meter[id].meter.P[3] = meter[id].meter.P[0] + meter[id].meter.P[1] + meter[id].meter.P[2];
		// meter[id].meter.Q[3] = meter[id].meter.Q[0] + meter[id].meter.Q[1] + meter[id].meter.Q[2];
		// meter[id].meter.S[3] = meter[id].meter.S[0] + meter[id].meter.S[1] + meter[id].meter.S[2];
		meter[id].meter.PF[3] = (meter[id].meter.PF[0] + meter[id].meter.PF[1] + meter[id].meter.PF[2])/3;
		meter[id].meter.dPF[3] = (meter[id].meter.dPF[0] + meter[id].meter.dPF[1] + meter[id].meter.dPF[2])/3;
	
		meter[id].meter.Itot = meter[id].meter.I[0] + meter[id].meter.I[1] + meter[id].meter.I[2];
		meter[id].meter.In = makeRdData(123, 0,7);
		meter[id].meter.Isum = makeRdData(321, 0,7);
		meter[id].meter.Ig = makeRdData(98, 0,7);
	
		meter[id].meter.Uangle[0] = makeRdData(12, 0,7);
		meter[id].meter.Uangle[1] = makeRdData(252, 0,7);
		meter[id].meter.Uangle[2] = makeRdData(122, 0,7);
	
		meter[id].meter.Iangle[0] = makeRdData(12+15, i,7);
		meter[id].meter.Iangle[1] = makeRdData(252+16, i,7);
		meter[id].meter.Iangle[2] = makeRdData(122+17, i,7);
	
		for(i=0; i<2; i++) {
			meter[id].meter.Ubal[i] = makeRdData(16, i,2);
			meter[id].meter.Uzs[i] = makeRdData(23, i,3);
			meter[id].meter.Ups[i] = makeRdData(29, i,4);
			meter[id].meter.Uns[i] = makeRdData(36, i,5);
			meter[id].meter.Izs[i] = makeRdData(43, i,6);
			meter[id].meter.Ips[i] = makeRdData(49, i,7);
			meter[id].meter.Ins[i] = makeRdData(56, i,8);
			meter[id].meter.Ibal[i] = makeRdData(63, i,9);
		}

		{
			HARMONICS *pHD = &meter[id].hd;

			for(i=0; i<3; i++) {
				for(j=0; j<64; j++) {
					if(j < 15) {
						if(j%2==0) {
							pHD->U[i][j] = makeRdData(2+i, i, 3);
							pHD->Upp[i][j] = makeRdData(1+i, i, 3);
							pHD->I[i][j] = makeRdData(5+i, i, 3);
						}
						else {
							pHD->U[i][j] = makeRdData(11+i, i, 5);
							pHD->Upp[i][j] = makeRdData(21+i, i, 5);
							pHD->I[i][j] = makeRdData(15+i, i, 5);
						}
					}
					else {
						if(j%2==0) {
							pHD->U[i][j] = makeRdData(1+i, i, 5);
							pHD->Upp[i][j] = makeRdData(2.5+i, i,5);
							pHD->I[i][j] = makeRdData(1.6+i, i, 5);
						}
						else {
							pHD->U[i][j] = makeRdData(5+i, i, 4);
							pHD->Upp[i][j] = makeRdData(7.5+i, i, 4);
							pHD->I[i][j] = makeRdData(10+i, i, 4);
						}
					}
				}
			}
		}

		// total kwh
		EGY_TOTAL(meter[id].egy.Ereg32[0], EGY_MODE_KWH, EGY_SIGN_IMPORT) = 123456;
		EGY_TOTAL(meter[id].egy.Ereg32[0], EGY_MODE_KWH, EGY_SIGN_EXPORT) = 654;
		// this kwh
		EGY_TOTAL(meter[id].egy.Ereg32[1], EGY_MODE_KWH, EGY_SIGN_IMPORT) = 7890;
		EGY_TOTAL(meter[id].egy.Ereg32[1], EGY_MODE_KWH, EGY_SIGN_EXPORT) = 543;
		// last kwh
		EGY_TOTAL(meter[id].egy.Ereg32[2], EGY_MODE_KWH, EGY_SIGN_IMPORT) = 123;
		EGY_TOTAL(meter[id].egy.Ereg32[2], EGY_MODE_KWH, EGY_SIGN_EXPORT) = 456;

		// total kvarh
		EGY_TOTAL(meter[id].egy.Ereg32[0], EGY_MODE_KVARH, EGY_SIGN_IMPORT) = 11234;
		EGY_TOTAL(meter[id].egy.Ereg32[0], EGY_MODE_KVARH, EGY_SIGN_EXPORT) = 654321;
		// this kvarh
		EGY_TOTAL(meter[id].egy.Ereg32[1], EGY_MODE_KVARH, EGY_SIGN_IMPORT) = 1356;
		EGY_TOTAL(meter[id].egy.Ereg32[1], EGY_MODE_KVARH, EGY_SIGN_EXPORT) = 785;
		// last kvarh
		EGY_TOTAL(meter[id].egy.Ereg32[2], EGY_MODE_KVARH, EGY_SIGN_IMPORT) = 548;
		EGY_TOTAL(meter[id].egy.Ereg32[2], EGY_MODE_KVARH, EGY_SIGN_EXPORT) = 145;

		// total kvah
		EGY_TOTAL(meter[id].egy.Ereg32[0], EGY_MODE_KVAH, EGY_SIGN_IMPORT) =
			EGY_TOTAL(meter[id].egy.Ereg32[0], EGY_MODE_KWH, EGY_SIGN_IMPORT) +
			EGY_TOTAL(meter[id].egy.Ereg32[0], EGY_MODE_KWH, EGY_SIGN_EXPORT) +
			EGY_TOTAL(meter[id].egy.Ereg32[0], EGY_MODE_KVARH, EGY_SIGN_IMPORT) +
			EGY_TOTAL(meter[id].egy.Ereg32[0], EGY_MODE_KVARH, EGY_SIGN_EXPORT);
		// this kvah
		EGY_TOTAL(meter[id].egy.Ereg32[1], EGY_MODE_KVAH, EGY_SIGN_IMPORT) =
			EGY_TOTAL(meter[id].egy.Ereg32[1], EGY_MODE_KWH, EGY_SIGN_IMPORT) +
			EGY_TOTAL(meter[id].egy.Ereg32[1], EGY_MODE_KWH, EGY_SIGN_EXPORT) +
			EGY_TOTAL(meter[id].egy.Ereg32[1], EGY_MODE_KVARH, EGY_SIGN_IMPORT) +
			EGY_TOTAL(meter[id].egy.Ereg32[1], EGY_MODE_KVARH, EGY_SIGN_EXPORT);
		// last kvah
		EGY_TOTAL(meter[id].egy.Ereg32[2], EGY_MODE_KVAH, EGY_SIGN_IMPORT) =
			EGY_TOTAL(meter[id].egy.Ereg32[2], EGY_MODE_KWH, EGY_SIGN_IMPORT) +
			EGY_TOTAL(meter[id].egy.Ereg32[2], EGY_MODE_KWH, EGY_SIGN_EXPORT) +
			EGY_TOTAL(meter[id].egy.Ereg32[2], EGY_MODE_KVARH, EGY_SIGN_IMPORT) +
			EGY_TOTAL(meter[id].egy.Ereg32[2], EGY_MODE_KVARH, EGY_SIGN_EXPORT);

		//	srand(time(NULL));
	}
}


void Test_task(void *arg)
{
	int	 dTime;

	dTime = db.etc.testMode_Period * 1000;

	if(dTime == 0)
		dTime = 5000;
	while(1){
		makeRandomData();
		os_dly_wait(dTime);
	}
}

/* [캡처 로테이션] mask에 맞고 접두어 집합(fx)에 속하는 파일이 keepN 초과면
 *  시간상 가장 오래된 1개 삭제. FS_task가 fsFileLock 보유 중에 호출한다.
 *  ffind/info.name 은 순수 파일명(경로 없음). FAT="WSAG_20260920T...d",
 *  NOR 플랫="tpq_WSAG_20260920T...d"(폴더 접두어 포함). 아래 헬퍼는 두 형태 모두 처리:
 *  - capNameInGroup: TRG_PQ_DIR DIRSEP 접두어가 있으면 건너뛴 뒤 fx(WSAG_ 등)와 비교.
 *  - capTsPart: 첫 숫자('2026...')부터 반환 → 접두어 길이·글자수 변화와 무관하게 순수
 *    타임스탬프(YYYYMMDDT...)만 비교(접두어는 모두 영문·숫자없음이라 안전). */
static const char *const CAP_W_FX[] = { "WSAG_", "WSWL_", "WOC_", "WINT_" };	/* 파형(LF) 캡처(WINT=인터럽션) */
static const char *const CAP_D_FX[] = { "DSAG_", "DSWL_", "DOC_", "DINT_" };	/* RMS 캡처(DINT=인터럽션) */

#define	TRG_PQ_PREFIX_STR	TRG_PQ_DIR DIRSEP	/* 폴더/접두어 부분(플랫="tpq_", FAT="\trg_pq\") */

/* info.name 에서 폴더 접두어(TRG_PQ_DIR DIRSEP)를 건너뛴 그룹명 시작 포인터.
 *  FAT는 접두어가 없으므로 nm 그대로, 플랫은 "tpq_" 뒤(WSAG_...)를 가리킨다. */
static const char *capStripDir(const char *nm) {
	size_t pfx = sizeof(TRG_PQ_PREFIX_STR) - 1;
	if (pfx > 0 && strncmp(nm, TRG_PQ_PREFIX_STR, pfx) == 0)
		return nm + pfx;
	return nm;
}

static int capNameInGroup(const char *nm, const char *const *fx, int nfx) {
	const char *g = capStripDir(nm);
	int i;
	for (i = 0; i < nfx; i++) {
		if (strncmp(g, fx[i], strlen(fx[i])) == 0)
			return 1;
	}
	return 0;
}

/* 순수 타임스탬프(첫 숫자부터) 반환 — 그룹 접두어(WSAG_ 등, 영문) 길이차 무시하고
 *  YYYYMMDDT...로 시간순 정렬. 숫자가 없으면(비정상) 이름 전체 반환. */
static const char *capTsPart(const char *nm) {
	const char *p = nm;
	while (*p && (*p < '0' || *p > '9'))
		p++;
	return *p ? p : nm;
}

static void trimCaptureGroup(const char *mask, const char *dir,
                             const char *const *fx, int nfx, int keepN) {
	FINFO info;
	char oldest[64], path[96];
	int count = 0, have = 0, res;

	info.fileID = 0;
	while (ffind(mask, &info) == 0) {
		const char *nm = (const char *)info.name;
		FS_FIND_YIELD();
		if (!capNameInGroup(nm, fx, nfx))
			continue;
		count++;
		if (!have || strcmp(capTsPart(nm), capTsPart(oldest)) < 0) {
			strcpy(oldest, nm);
			have = 1;
		}
	}
	if (have && count > keepN) {
		/* 플랫(NOR): info.name 이 이미 폴더 접두어 포함 전체 파일명 → 그대로 삭제.
		 *  FAT: info.name 은 폴더 없는 순수 파일명 → dir + DIRSEP 를 앞에 붙여 전체 경로 구성. */
		if (strncmp(oldest, TRG_PQ_PREFIX_STR, sizeof(TRG_PQ_PREFIX_STR) - 1) == 0)
			strcpy(path, oldest);
		else
			sprintf(path, "%s" DIRSEP "%s", dir, oldest);
#ifdef USE_CMSIS_RTOS2
		res = fdelete(path, NULL);
#else
		res = fdelete(path);
#endif
		printf("trimCapture: delete %s (n=%d>%d, res=%d)\n", path, count, keepN, res);
	}
}

// case 1: Update 하는경우
// size:115232, 107ms, 234ms,  233ms, 496ms, 509ms, 473ms,
// case 2: 새로 만드는 경우
// size:115232, 279ms, 145ms, 78ms, 71ms, 169ms, 74ms
static void trimFixedRecordFileFs(const char *path, uint32_t recSize, uint32_t keepCount) {
#ifdef USE_CMSIS_RTOS2
	fsFileInfo info;
#else
	FINFO info;
#endif
	FILE *ftrim;
	uint8_t *buf;
	uint32_t keepBytes, copyOffset;

	info.fileID = 0;
	if (ffind(path, &info) != 0) {
		return;
	}

	keepBytes = recSize * keepCount;
	if (info.size <= keepBytes) {
		return;
	}

	copyOffset = info.size - keepBytes;
	ftrim = fopen(path, "rb");
	if (ftrim == NULL) {
		return;
	}
	if (fseek(ftrim, copyOffset, SEEK_SET) != 0) {
		fclose(ftrim);
		return;
	}

	buf = (uint8_t *)malloc(keepBytes);
	if (buf == NULL) {
		fclose(ftrim);
		return;
	}
	if (fread(buf, 1, keepBytes, ftrim) != keepBytes) {
		free(buf);
		fclose(ftrim);
		return;
	}
	fclose(ftrim);

	ftrim = fsSafeOpen(path);		/* [26/12/02] 공간 없으면 옛 파일 유지 */
	if (ftrim != NULL &&
	    fsSafeClose(path, ftrim, fwrite(buf, 1, keepBytes, ftrim) == keepBytes) == 0) {
		printf("trimFixedRecordFileFs: %s -> keep %u records\n", path, keepCount);
	}
	free(buf);
}

static void demandIoTick(void);
static void egyIoTick(void);

/* [26/11/16 진단] FS_task 구간별 소요시간 — FSLAG_MS 이상이면 출력.
 *  웹 HTTP 태스크가 FS_task 와 같은 LOW 이고 OS_ROBIN=0 이라, FS_task 가 오래 돌면 웹이 응답하지 못한다('----').
 *  [LOWLAG](iom.c) 시각과 함께 보아 어느 구간이 원인인지 확정한다. */
#define FSLAG_MS	1000
static void fsLagChk(const char *tag, uint64_t t0)
{
	uint32_t dt = (uint32_t)(sysTick64 - t0);

	if (dt >= FSLAG_MS)
		printf("[FSLAG] %s %ums @%02d:%02d:%02d\n", tag, (unsigned)dt,
		       meter[0].cntl.tod.tm_hour, meter[0].cntl.tod.tm_min, meter[0].cntl.tod.tm_sec);
}

void FS_task(void *arg)
{
	FILE *fp=NULL;
	FS_MSG *pmsg;
	uint8_t *ptr;
	int length, cnt=0, i, ix, id=0;
	uint64_t t1, t2, tl;
	uint32_t t3;
	uint32_t notificationValue;
	EVENT_U elog;

	fsFileLockInit();

#ifdef __FREERTOS	
	fsQ.tid = xTaskGetCurrentTaskHandle();
#else
	fsQ.tid = os_tsk_self();
#endif
	
	/* 한도 50(5초) → 250(25초): NOR EFS 의 ffind 검색(ql/qw·trend·캡처 정리)이 1회 수 초씩 걸려
	 *  _WDT_EN 빌드에서 정상 동작 중에도 감시 초과로 리셋될 수 있음 (26/11/04 실측 3.6~9초).
	 *  errCnt 가 uint8_t 라 255 를 넘는 한도는 감시가 무력화되므로 250 이 상한. */
	_enableTaskMonitor(Tid_Fs, 250);

	/* [태스크 통합] 옛 Trend_Task 시작부의 헤더검증을 FS_task 로 흡수(1회).
	 *  기존 트렌드 파일의 header 와 현재 trend 설정을 비교해 다르면 rename 한다. */
	checkTrendHeader();

	t3 = sysTick32;
	while (meter[id].cntl.runFlag) {
#ifdef __FREERTOS		
      xTaskNotifyWait(0, 0xFFFFFFFF, &notificationValue, pdMS_TO_TICKS(100));
#else
      os_evt_wait_and(0x1, 100);
#endif		
		//printf("[Fs:%d]\n", sysTick32-t3);
		t3 = sysTick32;
		
		meter[0].cntl.wdtTbl[Tid_Fs].count++;

		tl = sysTick64;
		if (fsQ.fr != fsQ.re) {
			fsFileLock();
			while (fsQ.fr != fsQ.re) {
				t1 = sysTick64;
				pmsg = &fsQ.mQ[fsQ.re];

			// delete
			if (strcmp(pmsg->mode, "rm") == 0) {
#ifdef USE_CMSIS_RTOS2				
            fdelete(pmsg->fname, NULL);				
#else
				fdelete(pmsg->fname);
#endif				
				t2 = sysTick64;			
				printf("FS, delete(%s, %s), elap=%lld\n", pmsg->fname, pmsg->mode, t2-t1);
			}
			else if (strcmp(pmsg->mode, "ff") == 0) {
				/* [RL-FlashFS] r+b 인플레이스 갱신은 FAT 손상 → 재부팅 시 이벤트 유실.
				 *  alarm FIFO(alarmFifoFileAppend)와 동일하게 RAM eventFifo 스냅샷을 wb로 전체 재기록. */
				int eid = pmsg->argv & 0xff;

				if (eid >= 0 && eid < METER_CH_COUNT) {
					EVENT_FIFO *pEF = &meter[eid].eventFifo;
					int en = pEF->count, ei, ok;

					if (en > N_EVENT_FIFO)
						en = N_EVENT_FIFO;
					fp = fsSafeOpen(pmsg->fname);	/* [26/12/02] 공간 없으면 옛 FIFO 파일 유지 */
					if (fp != NULL) {
						memset(&elog, 0, sizeof(elog));
						elog.head.magic = 0x1234abcd;	/* == EVENT_FIFO_MAGIC(하단 정의) */
						elog.head.fr    = pEF->fr;
						elog.head.count = en;
						elog.head.ts    = sysTick1s;
						ok = (fwrite(&elog, sizeof(elog), 1, fp) == 1);
						for (ei = 0; ei < en; ei++)
							ok &= (fwrite(&pEF->elog[ei], sizeof(EVENT_U), 1, fp) == 1);
						fsSafeClose(pmsg->fname, fp, ok);
					}
				}
			}
			else if (strcmp(pmsg->mode, "af") == 0 || strcmp(pmsg->mode, "al") == 0) {
				alarmFsDispatch(pmsg);
			}
			else {
				const void *payload = fsMsgPayload(pmsg);

				fp = fopen(pmsg->fname, pmsg->mode);
				if (fp != NULL && payload != NULL) {
					fwrite(payload, pmsg->size, 1, fp);
					fclose(fp);
					if ((strcmp(pmsg->mode, "ab") == 0) &&
						(strncmp(pmsg->fname, EVENT_LIST_FILE, strlen(EVENT_LIST_FILE)) == 0)) {
						trimFixedRecordFileFs(pmsg->fname, sizeof(EVENT_LOG), EVENT_LOG_CAP);
					}
					/* 원격 링크 로그인 기록(web.c) — 최근 REMOTE_LOG_KEEP건만 유지 */
					else if ((strcmp(pmsg->mode, "ab") == 0) && (strcmp(pmsg->fname, REMOTE_LOG_FILE) == 0)) {
						trimFixedRecordFileFs(pmsg->fname, REMOTE_LOG_REC, REMOTE_LOG_KEEP);
					}
					/* [로테이션] PQ 캡처: W계열/D계열 각각 최근 CAP_KEEP_EVENTS 이벤트만 유지.
					 *  하드코딩 9 제거 — 접두어 길이(플랫 "tpq_W"=5 vs FAT "\trg_pq\W"=9)에 맞춰 sizeof-1 사용. */
					else if (strncmp(pmsg->fname, TRG_PQ_W_PREFIX, sizeof(TRG_PQ_W_PREFIX) - 1) == 0) {
						trimCaptureGroup(TRG_PQ_W_MASK, TRG_PQ_DIR, CAP_W_FX, 4, CAP_KEEP_EVENTS);
					}
					else if (strncmp(pmsg->fname, TRG_PQ_D_PREFIX, sizeof(TRG_PQ_D_PREFIX) - 1) == 0) {
						trimCaptureGroup(TRG_PQ_D_MASK, TRG_PQ_DIR, CAP_D_FX, 4, CAP_KEEP_EVENTS);
					}
				}
				t2 = sysTick64;			
				printf("FS, write(%s, %s, %d), elap=%lld\n", pmsg->fname, pmsg->mode, pmsg->size, t2-t1);
			}

				if (++fsQ.re >= FS_MSG_CNT) {
					fsQ.re = 0;
				}
			}
			fsFileUnlock();
		}
		else if (meter[id].cntl.saveSetting == 0x1234) {
			/* 파일: SETTINGS 단일(db). PT/CT는 db.pt[id]/ct[id], PQE는 meter[] */
			memcpy(&db, &meter[0].setting, sizeof(SETTINGS));
			/* layoutVer는 내부값 — Modbus(7159)·설정 백업복원으로 쓰인 값이 저장되면
			 * 다음 부팅에 레이아웃 불일치로 설정 전체가 초기화되므로 펌웨어 값으로 고정 */
			db.comm.layoutVer = SETTINGS_LAYOUT_VER;
			saveSettings(&db);
			storeAlarmDef();	/* 알람설정(almSet) 영속화 — SETTINGS에 미포함이라 별도 저장 */
			requestAlarmDefApply();	/* 판정값(alarm.st[])에 즉시 반영 — alarmProc 다음 1초에 적용 */
			storePqeDef();		/* PQE/Transient/Waveform/Trend 설정 영속화 — SETTINGS 미포함, 별도 저장 */
			storeEnergy();		/* 에너지 편집(Energy Edit) 영속화 — Save Set에서만 FRAM 저장 */

			meter[id].cntl.saveSetting = 0;
			/* 재부팅 없이 설정 저장(웹 설정 저장 지원) — 기존 runFlag=0(→taskMonitor 재부팅)·
			 * osDelayTask(2000) 제거. 저장(settings.dat)만 수행. 재초기화가 필요한 설정
			 * (네트워크/PT·CT 등)은 별도 reboot 명령(7798)으로 반영한다. */
			printf("... save settings, ip=%d.%d.%d.%d\n",
				pdbk->comm.ip0[0], pdbk->comm.ip0[1], pdbk->comm.ip0[2], pdbk->comm.ip0[3]);
		}
		else if (meter[id].cntl.factReset == 0x1234) {
			/* db 공장초기화: 예전에는 runFlag=0만 하고 끝나 taskMonitor가 WDT로
			 * 재부팅될 때까지 측정/스캔 태스크는 멈췄는데 리셋은 늦어져 멈춘 것처럼 보임 */
			{
				int ch;

				for (ch = 0; ch < METER_CH_COUNT; ch++) {
					initSettings(ch);
					initExtSettings(ch);
				}
			}
			build_set_db();
			memcpy(&db, &meter[0].setting, sizeof(SETTINGS));
			saveSettings(&db);
			snmpCfgFactoryReset();	/* SNMP 커뮤니티·비밀값 파일도 삭제(재배치·반납 시 잔존 방지) */
			meter[id].cntl.factReset = 0;
			meter[id].cntl.saveSetting = 0;
			printf("[[INITDB: saved, NVIC_SystemReset]]\n");
			rstMark(RST_FACTORY, 0);	/* [26/12/14] 리셋 원인 */
			NVIC_SystemReset();
			meter[id].cntl.runFlag = 0;
		}
		else if (meter[id].cntl.rebootFlag == 0x1234) {
			/* 재시작: 실제 리셋은 taskMonitor 의 (wdtEn==0 && runFlag==0)
			 * → Board_WDT_Enable() 경로(외부 WDT OFF->ON arming)에서만 일어난다.
			 * SV300_3CH(_WDT_EN 미정의)는 wdtEn=0 이라 정상 리셋되지만,
			 * _WDT_EN 빌드는 wdtEn=1 이라 else 분기로 빠져 리셋이 안 됐다.
			 * 여기서 WDT off + wdtEn=0 으로 만들어 SV300_3CH 와 동일 경로를 타게 한다. */
			meter[id].cntl.rebootFlag = 0;
			Board_WDT_Disable();		/* 외부 WDT OFF → 이후 taskMonitor 의 Enable 이 OFF->ON 전이가 됨 */
			pcntl->wdtEn = 0;			/* taskMonitor 가 reboot(Board_WDT_Enable) 분기를 타게 */
			pcntl->runFlag = meter[id].cntl.runFlag = 0;
			printf("[[reboot: external WDT reset ...]]\n");
		}

		fsLagChk("fsQ/cmd", tl);

		/* [태스크 통합] 옛 Trend_Task 루프 본문 흡수. tm_min 이 바뀐 뒤 최대 100ms(폴링주기)
		 *  안에 1분 1회만 실제 동작하고, 같은 분이면 즉시 return 이라 매 루프 호출해도 무해.
		 *  fsQ 처리와 같은 태스크라 flash write 가 순차 실행되어 경합이 없다. */
		tl = sysTick64;
		trendTick();
		fsLagChk("trend", tl);

		/* [26/11/04] PQ 10분 기록(ql/qw)을 미터 태스크(REALTIME)에서 넘겨받아 처리 + 하루 1회 정리 */
		tl = sysTick64;
		pqIoTick();
		fsLagChk("pq", tl);

		/* [26/11/04] 15분 demand 파일 기록(Metering_Task 에서 넘겨받음) */
		tl = sysTick64;
		demandIoTick();
		fsLagChk("demand", tl);

		/* [26/11/05] 에너지 로그(1시간/egy15/월 아카이브) 파일 기록(Metering_Task 에서 넘겨받음) */
		tl = sysTick64;
		egyIoTick();
		fsLagChk("energy", tl);

		/* [26/12/02] NOR 남은 공간 감시(1시간) + 조각 모음(부족 시 새벽·위급 시 즉시·콘솔 DEFRAG) — FS.c */
		fsMaintTick();
	}

	// wait forever
	printf("FS_task stopped ...\n");
#ifdef __FREERTOS	
	vTaskSuspend(NULL);
#else
	os_evt_wait_and(0xffff, 0xffff);
#endif	
}


FAST_RMS *_getFastRMSBuf(int id, int ix) 
{
	if (id < 0 || id >= METER_CH_COUNT)
		id = 0;
	if (ix < 0) 
		return &rmsWin[id].buf[N_FASTRMS_BUF-1];
	else if (ix == N_FASTRMS_BUF) 
		return &rmsWin[id].buf[0];
	else 
		return &rmsWin[id].buf[ix];
}


void RMSCapture(int id, int ix) {
	FAST_RMS *pCur, *pNext, *pWin;
	uint64_t Ts;
	int i, pos, eType, preCyc, postCyc, preSamp, evpos, sf, sp;
	FILE *fp;
	FS_MSG fsmsg;
	PQ_EVENT *pqE;
	RMS_CAP *pCap;
	char path[64];

	if (id < 0 || id >= METER_CH_COUNT)
		return;
	pCap = &rmsCap[id];
	pqE = &meter[id].cntl.pqe;
	
	pCur  = _getFastRMSBuf(id, ix);
	pNext = _getFastRMSBuf(id, ix+1);
	
	if (pqE->rQ.fr == pqE->rQ.re) 
		return;
	
	Ts = pqE->rQ.Q[pqE->rQ.re].Ts;

	/* [견고화] pNext(아직 미채움) 대신 프레임 길이로 이벤트 프레임을 ix(=re)에서 뒤로 찾고,
	   post(1200샘플≈10프레임) 확보될 때까지 대기한 뒤 ix를 이벤트 프레임으로 재설정.
	   → 프레임정렬 실패/stuck·미완성 post 로 D(RMS)캡처가 누락되던 문제 해결. */
	{
		uint64_t frameDur = (uint64_t)meter[id].cntl.nFastRMS * 1000 / FREQ_HZ(db.freq);
		int efr = ix, kk, ahead, found = 0;
		for (kk = 0; kk < N_FASTRMS_BUF; kk++) {
			FAST_RMS *pe = _getFastRMSBuf(id, efr);
			if (pe->ts != 0 && pe->ts <= Ts && Ts < pe->ts + frameDur) { found = 1; break; }
			if (--efr < 0) efr = N_FASTRMS_BUF - 1;
		}
		if (!found) { pqE->rQ.re = (pqE->rQ.re + 1) % 8; return; }	/* 링 밖(오래됨) → 이벤트 폐기 */
		ahead = ix - efr; if (ahead < 0) ahead += N_FASTRMS_BUF;
		if (ahead < 11) return;						/* post 데이터 부족 → 다음 프레임에 재시도 */
		ix = efr;							/* 이벤트 프레임으로 재설정 → 이하 기존 로직 그대로 */
		pCur  = _getFastRMSBuf(id, ix);
		pNext = _getFastRMSBuf(id, ix+1);
	}

	if (pCur->ts <= Ts && Ts < pNext->ts) {
		i = 1000./FREQ_HZ(db.freq);	// 시간간격		
		evpos = (int)((Ts - pCur->ts)/i);	// 이벤트의 프레임내 위치
		/* [정렬] 파형(W)과 동일 pre/post 비율(rcrd[0])을 1200샘플 창에 비례 배치 → 트리거 위치 일치 */
		preCyc = meter[id].rcrd[0].pre; postCyc = meter[id].rcrd[0].post;
		if (preCyc <= 0 && postCyc <= 0) { preCyc = DEF_PRE_CYC; postCyc = DEF_POST_CYC; }
		if (preCyc < 0) preCyc = 0; if (postCyc < 0) postCyc = 0;
		if (preCyc + postCyc <= 0) postCyc = 1;
		preSamp = (int)((long)preCyc * 1200 / (preCyc + postCyc));
		if (preSamp < 0) preSamp = 0; if (preSamp > 1199) preSamp = 1199;
		sf = ix; sp = evpos - preSamp;		// 시작 = 이벤트에서 preSamp 만큼 뒤로
		while (sp < 0) { sp += meter[id].cntl.nFastRMS; if (--sf < 0) sf += N_FASTRMS_BUF; }
		pCap->pos  = preSamp;			// 캡처 내 트리거 위치 = pre 샘플수
		pCap->ts   = Ts;
		pCap->mask = pqE->rQ.Q[pqE->rQ.re].mask;
		eType       = pqE->rQ.Q[pqE->rQ.re].eType;
		
		pqE->rQ.re = (pqE->rQ.re+1)%8;
		
		printf("===> PQ EVENT(%d): efr=%d ts=%lld preSamp=%d\n", eType, ix, Ts, preSamp);
		
		ix = sf; pos = sp;			// 트리거 preSamp 앞선 지점부터 복사
		pWin = _getFastRMSBuf(id, ix);				
		
		pCap->ver = 1;		// 포맷: 전압+전류 동시저장
		for (i=0; i<1200; i++) {
			pCap->rms[0][i] = scaleVrms(id, pWin->U[0][pos]);	// 전압 RMS
			pCap->rms[1][i] = scaleVrms(id, pWin->U[1][pos]);
			pCap->rms[2][i] = scaleVrms(id, pWin->U[2][pos]);
			pCap->I[0][i]   = scaleIrms(id, pWin->I[0][pos]);	// 전류 RMS
			pCap->I[1][i]   = scaleIrms(id, pWin->I[1][pos]);
			pCap->I[2][i]   = scaleIrms(id, pWin->I[2][pos]);

			if (++pos >= meter[id].cntl.nFastRMS) {
				pos = 0;
				if (++ix >= N_FASTRMS_BUF) ix = 0;
				pWin = _getFastRMSBuf(id, ix);
			}
		}
#ifdef _DIRECT_FS
//		fp = fopen("RMS_Cap.csv", "w");
//		if (fp != NULL) {
//			for (i=0; i<1200; i++) {
//				fprintf(fp, "%f, %f, %f\n", rmsCap.U[0][i], rmsCap.U[1][i], rmsCap.U[2][i]);
//			}
//			fclose(fp);
//		}		
#else	
		// FS_Task에 쓰기 요청한다 
		if (eType == E_SAG) {
			strcpy(path, TRG_PQ_DIR DIRSEP "DSAG_");
		}
		else if (eType == E_SWELL) {
			strcpy(path, TRG_PQ_DIR DIRSEP "DSWL_");
		}
		else if (eType == E_OC) {
			strcpy(path, TRG_PQ_DIR DIRSEP "DOC_");
		}
		else if (eType == E_sINTR || eType == E_lINTR) {
			strcpy(path, TRG_PQ_DIR DIRSEP "DINT_");
		}
		else
			return;
		
		getTrgFileName(path, Ts, fsmsg.fname);
		strcpy(fsmsg.mode, "wb");
		fsmsg.pbuf = pCap;
		fsmsg.size = sizeof(RMS_CAP);
		putFsQ(&fsmsg);				
#endif			
	}
}


void updatePresentDemand(int id) {
	int i, dInterval;
	float mult;
	DEMAND *pdm;

	if (id < 0 || id >= METER_CH_COUNT)
		return;
	pdm = &meter[id].dm;

	//dInterval = sysTick1s - meter[id].cntl.dmdStartTs;
	dInterval = meter[id].cntl.mInterval;
	mult = 3600./dInterval;
	
	for (i=0; i<DEMAND_PQ_DIR_COUNT; i++) {
		pdm->CD_P[i] = meter[id].cntl.dmdP[i]*mult;
		pdm->CD_Q[i] = meter[id].cntl.dmdQ[i]*mult;		
	}
	pdm->CD_S = meter[id].cntl.dmdS[0]*mult;
}

// 예측전력(Q) = 현재누적전력량 + 단위시간당 전력변화량 × 남은수요시간(분)
void updatePredictDemand(int id,float delta) {
	int mInterval;
	float mult;
	DEMAND *pdm;

	if (id < 0 || id >= METER_CH_COUNT)
		return;
	pdm = &meter[id].dm;

	mInterval = meter[id].cntl.mInterval; //sysTick1s - meter[id].cntl.dmdStartTs;
	mult = 60/(mInterval/60);
		
	if (delta < 0) delta = 0;
	pdm->PD_P = (meter[id].cntl.dmdP[0] + delta*(meter[id].cntl.dInterval-mInterval+1))*mult;
}

int updateMaxDemand(int id) {
	int i, mInterval, mult, wF=1;
	float dt;
	DEMAND *pdm;

	if (id < 0 || id >= METER_CH_COUNT)
		return 0;
	pdm = &meter[id].dm;

	meter[id].cntl.dmdEndTs = sysTick1s;
	//dInterval = meter[id].cntl.dmdEndTs - meter[id].cntl.dmdStartTs;	// 중간에 시간이 변경되면 Interval에 오류 발생
	mInterval = meter[id].cntl.mInterval;
		
	// dynamic demand I
	pdm->ddTime = sysTick1s;
	for (i=0; i<DEMAND_PHASE_COUNT; i++) {
		pdm->DD_I[i] = meter[id].cntl.dmdI[i]/mInterval;
		meter[id].cntl.dmdI[i] = 0;
	}
	
	// demand power = 누적값 * 60/주기(분) * 수집시간/실제수집시간
	// 
	mult = 60/(meter[id].cntl.dInterval/60);	// 60/주기(분)
	dt = (float)meter[id].cntl.dInterval/mInterval;	// 주기(초)/실제수집시간(초)
	// dynamic demand Power
	for (i=0; i<DEMAND_PQ_DIR_COUNT; i++) {
		pdm->DD_P[i] = meter[id].cntl.dmdP[i]*dt*mult;		
		pdm->DD_Q[i] = meter[id].cntl.dmdQ[i]*dt*mult;		
		meter[id].cntl.dmdP[i] = meter[id].cntl.dmdQ[i] = 0;
	}
	pdm->DD_S = meter[id].cntl.dmdS[0]*dt*mult;	
	meter[id].cntl.dmdS[0] = 0;
	
	printf("DD: %f, %f, %f, Interval=%d\n", pdm->DD_P[0], pdm->DD_Q[0], pdm->DD_S, mInterval);
	
	// max demand 갱신
	for (i=0; i<3; i++) {
		if (pdm->MD_I[i].value < pdm->DD_I[i]) {			
			pdm->MD_I[i].value = pdm->DD_I[i];
			pdm->MD_I[i].mdTime = sysTick1s;
			wF++;
		}
	}
	//
	for (i=0; i<2; i++) {
		if (pdm->MD_P[i].value < pdm->DD_P[i]) {
			pdm->MD_P[i].value = pdm->DD_P[i];
			pdm->MD_P[i].mdTime = sysTick1s;
			wF++;
		}
		
		if (pdm->MD_P[i].value < pdm->DD_P[i]) {
			pdm->MD_Q[i].value = pdm->DD_Q[i];
			pdm->MD_Q[i].mdTime = sysTick1s;
			wF++;
		}
	}
	if (pdm->MD_S.value < pdm->DD_S) {
		pdm->MD_S.value = pdm->DD_S;
		pdm->MD_S.mdTime = sysTick1s;
		wF++;
	}	
	
	meter[id].cntl.dmdStartTs = meter[id].cntl.dmdEndTs;
	
	return wF;
}


void updateDemandI(int id)
{
	int i;
	for (i=0; i<DEMAND_PHASE_COUNT; i++) {
		meter[id].cntl.dmdI[i] += meter[id].meter.I[i];
	}
}	


void copyDemandBin() {
	int i, id;
	DEMAND *pdm;

	for (id = 0; id < METER_CH_COUNT; id++) {
		pdm = &meter[id].dm;
		meter[id].dlog.ts = pdm->dmdLogTs;
		for (i = 0; i < 96; i++) {
			meter[id].dlog.DP_P_Log[i] = pdm->DP_P_Log[i];
		}
	}
}
// 00:00 ~ 00:15 분 까지 데이터는 0에 저장
void putDemandBin(int id, float dd, uint32_t utc) {
	int sod = (utc + TZ_SEC) % 86400;	/* [26/11/20] UTC ts → 로컬 하루 안의 초 */
	int bin = sod/900;
	int i;
	DEMAND *pdm;

	if (id < 0 || id >= METER_CH_COUNT)
		return;
	pdm = &meter[id].dm;

	// 날이 변경되면 금일데이터를 전일데이터에 복사
	if (bin == 0) {
		for (i=0; i<96; i++) {
			meter[id].dlog.DP_P_Log[i] = pdm->DP_P_Log[i];
			pdm->DP_P_Log[i] = 0;
		}
		meter[id].dlog.ts = pdm->dmdLogTs;
	}
	
	// 날이 변경되거나, 설정이 안되었으면 날짜 설정
	if (bin == 0 || pdm->dmdLogTs == 0) {
		pdm->dmdLogTs = utc;
	}
	pdm->DP_P_Log[bin] = dd;
}

// 현재 전력량을 임시 저장
void initEnergyLog(int id) {
	meter[id].cntl.egyBuf[0] = EGY_TOTAL(meter[id].egy.Ereg32[0], EGY_MODE_KWH, EGY_SIGN_IMPORT);
	meter[id].cntl.egyBuf[1] = EGY_TOTAL(meter[id].egy.Ereg32[0], EGY_MODE_KVARH, EGY_SIGN_IMPORT);
	meter[id].cntl.egyBuf[2] = EGY_TOTAL(meter[id].egy.Ereg32[0], EGY_MODE_KVARH, EGY_SIGN_EXPORT);
	meter[id].cntl.egyBuf[3] = EGY_TOTAL(meter[id].egy.Ereg32[0], EGY_MODE_KVAH, EGY_SIGN_IMPORT);
}


// mode : 1 (MD)
// mode : 2 (DD)
void resetDemand(int id, int mode) {
	int i;
	uint32_t ts = sysTick1s;
	DEMAND *pdm;

	if (id < 0 || id >= METER_CH_COUNT)
		return;
	pdm = &meter[id].dm;

	// clear MD
	for (i=0; i<DEMAND_PHASE_COUNT; i++) {
		pdm->MD_I[i].mdTime = sysTick1s;
		pdm->MD_I[i].value = 0;
	}
	
	for (i=0; i<DEMAND_PQ_DIR_COUNT; i++) {
		pdm->MD_P[i].mdTime = ts;
		pdm->MD_P[i].value = 0;
		pdm->MD_Q[i].mdTime = ts;
		pdm->MD_Q[i].value = 0;
		pdm->MD_S.mdTime = ts;
		pdm->MD_S.value = 0;
	}
	
	for (i=0; i<DEMAND_PHASE_COUNT; i++) {
		pdm->DD_I[i] = 0;
	}
	for (i=0; i<DEMAND_PQ_DIR_COUNT; i++) {
		pdm->DD_P[i] = 0;
		pdm->DD_Q[i] = 0;		
	}
	pdm->DD_S = 0;
	
	meter[id].cntl.dmdTs = sysTickDemand;
	meter[id].cntl.dmdStartTs = ts;
	
	// 
	pdm->dmdLogTs = 0;
	for (i=0; i<96; i++) {
		pdm->DP_P_Log[i] = 0;
	}
		
	meter[id].dlog.ts = 0;
	for (i=0; i<96; i++) {
		meter[id].dlog.DP_P_Log[i] = 0;
	}
}


/* [26/11/04] demand 파일 저장을 Metering_Task(HIGH) → FS_task(LOW)로 이관.
 *  예전: 채널마다 storeDemand()를 불러 15분마다 3채널 파일을 3번씩(9회, ~2.3초) HIGH 에서 기록
 *        → 그동안 SNMP/네트워크 지연, 정각·30분엔 PQ 기록과 겹쳐 timeout.
 *  지금: 미터 태스크는 해당 채널 스냅샷만 복사하고 비트를 세움 → FS_task 가 채널당 1회 기록.
 *  (스냅샷은 15분에 1번 갱신되므로 기록 도중 덮어쓰일 일은 사실상 없다) */
static DEMAND     dmSnap[METER_CH_COUNT]   __attribute__ ((section ("EXT_RAM"), zero_init));
static DEMAND_LOG dlogSnap[METER_CH_COUNT] __attribute__ ((section ("EXT_RAM"), zero_init));
static volatile uint32_t dmStorePending = 0;	/* bit id = 기록 대기 채널 */

static void storeDemandDefer(int id) {
	dmSnap[id] = meter[id].dm;
	dlogSnap[id] = meter[id].dlog;
	__disable_irq();
	dmStorePending |= (1UL << id);
	__enable_irq();
}

/* FS_task 루프에서 호출 */
static void demandIoTick(void) {
	FILE *fp;
	char path[64];
	uint32_t m;
	int id;

	__disable_irq();
	m = dmStorePending;
	dmStorePending = 0;
	__enable_irq();
	if (m == 0) {
		return;
	}
	fsFileLock();
	for (id = 0; id < METER_CH_COUNT; id++) {
		if ((m & (1UL << id)) == 0) continue;
		if (id == 0) sprintf(path, "%s", DEMAND_FILE);
		else sprintf(path, "%s" DIRSEP "demand.d%d", SYS_DIR, id);
		fp = fsSafeOpen(path);		/* [26/12/02] 공간 없으면 옛 파일 유지(종전: 삭제 후 생성 실패로 유실) */
		if (fp == NULL) {
			continue;
		}
		fsSafeClose(path, fp,
			fwrite(&dmSnap[id], sizeof(DEMAND), 1, fp) == 1 &&
			fwrite(&dlogSnap[id], sizeof(DEMAND_LOG), 1, fp) == 1);
	}
	fsFileUnlock();
}

int storeDemandNVR() {
	int os = 2048, ret = 0, id, i;
	
	for (id = 0; id < METER_CH_COUNT; id++) {
		meter[id].dm.magic = 0x1234;
		meter[id].dm.crc = gencrc_modbus((uint8_t *)&meter[id].dm, sizeof(DEMAND)-2);

		for (i = 0; i < 2; i++) {
			if (FramWrite(&meter[id].dm, os, sizeof(DEMAND)) == 0) {
				printf("FramWrite failed(%d, %d, %d)\n", id, os, sizeof(DEMAND));
				ret = -1;
			}
			os += 640;
		}
	}
	
	return ret;
}

void loadDemand() {
	FILE *fp;
	char path[64];
	int id;

	fsFileLock();
	for (id = 0; id < METER_CH_COUNT; id++) {
		int valid = 0;

		if (id == 0) sprintf(path, "%s", DEMAND_FILE);
		else sprintf(path, "%s" DIRSEP "demand.d%d", SYS_DIR, id);
		fp = fsSafeOpenRead(path);
		if (fp != NULL) {
			/* 두 블록 모두 정상 read + magic 일치해야 유효 (storeDemand는 파일 crc를
			 *  갱신하지 않아 crc는 stale 가능 → 안정 센티넬 magic으로만 검증) */
			if (fread(&meter[id].dm,   sizeof(DEMAND),     1, fp) == 1 &&
			    fread(&meter[id].dlog, sizeof(DEMAND_LOG), 1, fp) == 1 &&
			    meter[id].dm.magic == 0x1234) {
				valid = 1;
			}
			fclose(fp);
		}
		if (valid)
			continue;

		/* 파일 없음 또는 손상 → 기본값으로 재생성 */
		memset(&meter[id].dm, 0, sizeof(DEMAND));
		memset(&meter[id].dlog, 0, sizeof(DEMAND_LOG));
		meter[id].dm.magic = 0x1234;
		fp = fsSafeOpen(path);
		if (fp == NULL) {
			continue;
		}
		if (fsSafeClose(path, fp,
				fwrite(&meter[id].dm, sizeof(DEMAND), 1, fp) == 1 &&
				fwrite(&meter[id].dlog, sizeof(DEMAND_LOG), 1, fp) == 1) == 0)
			printf("[[Create/Reset Demand File(%s)]]\n", path);
	}
	fsFileUnlock();
}


int loadDemandNVR() {
	uint16_t os = 2048, crc;
	int i, id;
	
	for (id = 0; id < METER_CH_COUNT; id++) {
		for (i = 0; i < 2; i++) {
			FramRead(&meter[id].dm, os, sizeof(DEMAND));
			crc = gencrc_modbus((uint8_t *)&meter[id].dm, sizeof(DEMAND));
			if (id == (METER_CH_COUNT - 1) && crc == 0) {
				return 0;
			}

			os += 640;
		}
	}
	
	return -1;
}


// void storeIntDINVR(INTDI_STS_NVRAM *pDINvr){
// 	uint16_t os=2816, i;

// 	for(i=0; i<INT_DI_MAX; i++) {
// 		pDINvr->b_on_dim[i] = meter[id].cntl.diData[0][i];
// 		pDINvr->b_off_dim[i] = meter[id].cntl.diData[1][i];
// 	}

// 	pDINvr->magic = 0x1234;
// 	pDINvr->crc = gencrc_modbus((uint8_t *)&pDINvr, sizeof(INTDI_STS_NVRAM)-2);	

// 	if (FramWrite(pDINvr, os, sizeof(INTDI_STS_NVRAM)) == 0) 	
// 		printf("FramWrite failed(%d, %d)\n", os, sizeof(INTDI_STS_NVRAM));
// 	// else
// 	// 	printf("storeIntDINVR : FramWrite (%x, %d)\n", pDINvr->crc, sizeof(INTDI_STS_NVRAM));

// }

/* 에너지 FRAM(FM24CL64, 8KB) 이중 저장 위치. [26/11/06] 2번째 사본 512 → 4096 이동.
 *  ENERGY_NVRAM(1168B)이 512 를 넘은 뒤(6/17 d06bb47) 0/512 두 사본이 겹쳐 1번째가 항상 CRC 실패였다.
 *  FRAM 사용: 에너지#1 0~1167, 수요 2048~3967(storeDemand), 에너지#2 4096~5263.
 *  EGY_NVR_OS_LEGACY: 이전 2번째 위치 — 업데이트 직후 첫 부팅에 새 위치가 비어 있을 때만 읽는다. */
#define EGY_NVR_OS1			0
#define EGY_NVR_OS2			4096
#define EGY_NVR_OS_LEGACY	512

/* [26/11/16] 교대 저장 + 순번 + 쓰기 후 검증.
 *  종전: 같은 내용을 두 슬롯에 연속 기록 → 기록 중 전원 이상이면 두 사본이 같이 오염될 수 있었다.
 *  변경: 매번 "마지막 정상 슬롯의 반대편" 한쪽에만 seq+1 로 기록하고 다시 읽어 비교(최대 3회).
 *  실패하면 정상 슬롯은 그대로 남고, 다음 시도도 같은 반대편 슬롯에 한다(정상 사본 보존).
 *  부팅 시 CRC·magic·범위가 정상인 슬롯 중 seq 가 큰 쪽을 쓴다(loadEnergyNVR). */
#define EGY_NVR_WR_RETRY	3
#define EGY_NVR_SEQ(p)		((uint32_t)(p)->seqLo | ((uint32_t)(p)->seqHi << 16))
static const int egyNvrOs[2] = { EGY_NVR_OS1, EGY_NVR_OS2 };
static int      egyNvrSlot = 1;			/* 마지막 정상 기록 슬롯(0=OS1, 1=OS2) */
static uint32_t egyNvrSeq;				/* 마지막 정상 기록 순번 */
static ENERGY_NVRAM egyNvrImg, egyNvrChk;	/* 기록 이미지·검증/로드 버퍼(1168B, 스택 회피) */
uint32_t egyNvrWrFail;					/* 진단: 재시도 소진 실패 횟수 */

/* 반환 0 = 기록·검증 성공, -1 = 실패 */
int storeEnergyNVR(ENERGY_NVRAM *pEgyNvr) {
	int slot = egyNvrSlot ^ 1, os = egyNvrOs[slot], n;
	uint32_t seq = egyNvrSeq + 1;

	memcpy(&egyNvrImg, pEgyNvr, sizeof(ENERGY_NVRAM));	/* 기록 중 RAM 갱신과 분리된 스냅샷 */
	egyNvrImg.seqLo = (uint16_t)seq;
	egyNvrImg.seqHi = (uint16_t)(seq >> 16);
	egyNvrImg.crc = gencrc_modbus((uint8_t *)&egyNvrImg, sizeof(ENERGY_NVRAM)-2);

	for (n = 0; n < EGY_NVR_WR_RETRY; n++) {
		if (FramWrite(&egyNvrImg, os, sizeof(ENERGY_NVRAM)) &&
		    FramRead(&egyNvrChk, os, sizeof(ENERGY_NVRAM)) &&
		    memcmp(&egyNvrImg, &egyNvrChk, sizeof(ENERGY_NVRAM)) == 0) {
			egyNvrSlot = slot;
			egyNvrSeq  = seq;
			pEgyNvr->seqLo = egyNvrImg.seqLo;
			pEgyNvr->seqHi = egyNvrImg.seqHi;
			pEgyNvr->crc   = egyNvrImg.crc;
			return 0;
		}
		printf("[EGY] FRAM write/verify fail @%d (try %d)\n", os, n+1);
	}
	egyNvrWrFail++;
	printf("[EGY] FRAM store failed @%d, keep slot %d (fail cnt=%u)\n",
		os, egyNvrSlot, (unsigned)egyNvrWrFail);
	return -1;
}


int storeEnergyLogNVR(int sel, ENERGY_LOG *pEgyLog) {
	int os = (sel == 0) ? 1024 : (1024+512), ret=0;
	
	pEgyLog[sel].magic = 0x1234;
	pEgyLog[sel].crc = gencrc_modbus((uint8_t *)&pEgyLog[sel], sizeof(ENERGY_NVRAM)-2);	
	
	if (FramWrite(&pEgyLog[sel], os, sizeof(ENERGY_LOG)) == 0) {
		printf("FramWrite failed(%d, %d)\n", os, sizeof(ENERGY_LOG));
		ret = -1;
	}
	
	return ret;
}


// nvram energy를 meter영역으로 복사한다
void copyEreg32(int id) {
	int grp, mode, sign;
	uint32_t ieh;

	for (grp = 0; grp < ENERGY_GROUP_COUNT; grp++) {
		for (mode = 0; mode < ENERGY_MODE_COUNT; mode++) {
			for (sign = 0; sign < ENERGY_SIGN_COUNT; sign++) {
				ieh = (uint32_t)(EGY_VAL(egyNvr.Ereg64[id], mode, sign, grp) / EREG32_UNIT);
				EGY_VAL(meter[id].egy.Ereg32[EGY_PERIOD_TOTAL], mode, sign, grp) = ieh;

				ieh = EGY_VAL(egyNvr.month_wh[id], mode, sign, grp) / EREG32_UNIT;
				EGY_VAL(meter[id].egy.Ereg32[EGY_PERIOD_THIS_MONTH], mode, sign, grp) = ieh;

				EGY_VAL(meter[id].egy.Ereg32[EGY_PERIOD_LAST_MONTH], mode, sign, grp) =
					EGY_VAL(egyNvr.Ereg32_last[id], mode, sign, grp);
			}
		}
	}
}

void copyEreg64(ENERGY_REG64 *pdst, ENERGY_REG64 *psrc) {
	int ix=0, j;

	// j: kwh, kvarh, kvah
	memcpy(pdst, psrc, sizeof(ENERGY_REG64));
}

// meter 표시미러(Ereg32)를 nvram(egyNvr)으로 역복사한다 — 웹/Modbus Energy Edit 영구화.
//  copyEreg32()의 역방향(미러→마스터). 이후 storeEnergy()로 FRAM에 저장되어 리부팅 후에도 유지된다.
void applyEregEdit(int id) {
	int grp, mode, sign;

	for (grp = 0; grp < ENERGY_GROUP_COUNT; grp++) {
		for (mode = 0; mode < ENERGY_MODE_COUNT; mode++) {
			for (sign = 0; sign < ENERGY_SIGN_COUNT; sign++) {
				EGY_VAL(egyNvr.Ereg64[id], mode, sign, grp) =
					(uint64_t)EGY_VAL(meter[id].egy.Ereg32[EGY_PERIOD_TOTAL], mode, sign, grp) * EREG32_UNIT;
				EGY_VAL(egyNvr.month_wh[id], mode, sign, grp) =
					EGY_VAL(meter[id].egy.Ereg32[EGY_PERIOD_THIS_MONTH], mode, sign, grp) * EREG32_UNIT;
				EGY_VAL(egyNvr.Ereg32_last[id], mode, sign, grp) =
					EGY_VAL(meter[id].egy.Ereg32[EGY_PERIOD_LAST_MONTH], mode, sign, grp);
			}
		}
	}
	// 잔여 float 누산기 클리어(편집값 위에 이전 소수부가 재가산되지 않도록)
	memset(&meter[id].cntl.Ereg, 0, sizeof(meter[id].cntl.Ereg));
}


// nvram energy만 저장한다
int updateEhGrp(int id, int mode, int group, float diff) {
	int dir, ret = 0, dt;
	uint32_t ieh;
	float *pAccum;
	uint64_t *pCell;
	uint32_t *pMonthWh;

	if (diff > 0) {
		dir = EGY_SIGN_IMPORT;
	}
	else if (diff < 0) {
		dir = EGY_SIGN_EXPORT;
		diff = -diff;
	}
	else {
		return ret;
	}

	if (mode < 0 || mode >= ENERGY_MODE_COUNT)
		return ret;
	if (group < 0 || group >= ENERGY_GROUP_COUNT)
		return ret;

	pAccum = &EGY_VAL(meter[id].cntl.Ereg, mode, dir, group);
	*pAccum += diff;
	dt = (int)*pAccum;
	if (dt) {
		*pAccum -= (float)dt;

		pCell = &EGY_VAL(egyNvr.Ereg64[id], mode, dir, group);
		*pCell += dt;
		if (*pCell >= MAX_EREG64)
			*pCell -= MAX_EREG64;
		EGY_VAL(meter[id].egy.Ereg64, mode, dir, group) = *pCell;

		pMonthWh = &EGY_VAL(egyNvr.month_wh[id], mode, dir, group);
		*pMonthWh += dt;

		ieh = (uint32_t)(*pCell / EREG32_UNIT);
		if (EGY_VAL(meter[id].egy.Ereg32[EGY_PERIOD_TOTAL], mode, dir, group) != ieh)
			ret |= (1 << mode);

		ieh = *pMonthWh / EREG32_UNIT;
		if (EGY_VAL(meter[id].egy.Ereg32[EGY_PERIOD_THIS_MONTH], mode, dir, group) != ieh)
			ret |= (1 << mode);
	}

	return ret;
}

int updateEh(int id, int mode, float diff) {
	return updateEhGrp(id, mode, EGY_GRP_TOTAL, diff);
}


// int loadEnergyLogNVR(int sel, ENERGY_LOG *pEgyLog) {
// 	uint16_t os = 0, crc;
// 	int i, j, ret=0;
// 	//uint64_t eh;
	
// 	FramRead(&pEgyLog[sel], os, sizeof(ENERGY_LOG));
// 	crc = gencrc_modbus((uint8_t *)&pEgyLog[sel], sizeof(ENERGY_LOG));
// 	if (crc) {	
// 		printf(">>Error on EnergyLog(%d) <<<\n", sel);
// 		ret = -1;
// 	}
	
// 	return ret;
// }

static void initEnergyLogBlob(void *blob)
{
	ENERGY_LOG *plog = blob;

	memset(plog, 0, sizeof(ENERGY_LOG));
	plog->magic = 0x1234abcd;
	plog->ts = sysTick1s;
}

static void initEnergyNvrBlob(void *blob)
{
	ENERGY_NVRAM *pnvr = blob;

	memset(pnvr, 0, sizeof(ENERGY_NVRAM));
	pnvr->magic = ENERGY_NVRAM_MAGIC;
	pnvr->ts = sysTick1s;
}

/* fopen(rb) 실패 시 on_create로 blob 초기화 후 wb로 생성 */
static int loadOrCreateFsBlob(const char *path, void *blob, size_t nbytes,
	void (*on_create)(void *blob))
{
	FILE *fp;
	int ret;

	fsFileLock();
	fp = fsSafeOpenRead(path);
	if (fp != NULL) {
		if (fread(blob, nbytes, 1, fp) != 1)
			memset(blob, 0, nbytes);
		fclose(fp);
		fsFileUnlock();
		return 0;
	}

	if (on_create != NULL)
		on_create(blob);
	else
		memset(blob, 0, nbytes);

	fp = fsSafeOpen(path);
	if (fp == NULL || fsSafeClose(path, fp, fwrite(blob, nbytes, 1, fp) == 1) != 0) {
		printf("{{Can't create File(%s)}}\n", path);
		fsFileUnlock();
		return -1;
	}
	printf("[[Create File(%s)]]\n", path);
	ret = 0;
	fsFileUnlock();
	return ret;
}

/* [26/12/02] 블롭 하나를 통째로 다시 쓰기 — 임시 파일 경유(공간 없으면 옛 파일 유지). 호출자가 fsFileLock 보유 */
static int storeFsBlobLocked(const char *path, const void *blob, size_t nbytes)
{
	FILE *fp = fsSafeOpen(path);
	if (fp == NULL)
		return -1;
	return fsSafeClose(path, fp, fwrite(blob, nbytes, 1, fp) == 1);
}

static void getEnergyLogFileName(int id, int sel, char *path)
{
	if (id == 0) {
		strcpy(path, (sel == 0) ? ENERGY_LOG_FILE0 : ENERGY_LOG_FILE1);
	} else {
		sprintf(path, "%s" DIRSEP "egy_log%d_m%d.d", SYS_DIR, sel, id);
	}
}

static int loadOrCreateEnergyLog(int id, int sel)
{
	char path[64];

	if (id < 0 || id >= METER_CH_COUNT)
		return -1;

	getEnergyLogFileName(id, sel, path);
	return loadOrCreateFsBlob(path, &meter[id].elog[sel], sizeof(ENERGY_LOG), initEnergyLogBlob);
}

int loadEnergyLogFs(void)
{
	int id;

	for (id = 0; id < METER_CH_COUNT; id++) {
		if (loadOrCreateEnergyLog(id, 0) < 0)
			return -1;
		if (loadOrCreateEnergyLog(id, 1) < 0)
			return -1;
	}
	return 0;
}

/* 슬롯 이미지 검사: CRC·magic·Ereg64 범위. 반환 0 = 정상 */
static int checkEnergyNvrImg(const ENERGY_NVRAM *p, int os)
{
	int id, grp, mode, sign;

	if (gencrc_modbus((uint8_t *)p, sizeof(ENERGY_NVRAM))) {
		printf(">>Energy FRAM @%d CRC error <<<\n", os);
		return -1;
	}
	if (p->magic != ENERGY_NVRAM_MAGIC) {
		printf(">>Energy FRAM @%d magic mismatch(%x) <<<\n", os, (unsigned)p->magic);
		return -1;
	}
	for (id=0; id<ENERGY_CH_COUNT; id++) {
		for (grp=0; grp<ENERGY_GROUP_COUNT; grp++) {
			for (mode=0; mode<ENERGY_MODE_COUNT; mode++) {
				for (sign=0; sign<ENERGY_SIGN_COUNT; sign++) {
					if (EGY_VAL(p->Ereg64[id], mode, sign, grp) > MAX_EREG64) {
						printf(">>Energy FRAM @%d Ereg64[%d] grp=%d mode=%d sign=%d = %lld<<\n",
							os, id, grp, mode, sign, EGY_VAL(p->Ereg64[id], mode, sign, grp));
						return -1;
					}
				}
			}
		}
	}
	return 0;
}

/* 두 슬롯 중 정상이고 seq 가 큰 쪽을 로드(같으면 OS1 — 종전 펌웨어의 동일 이중 사본). 반환 0/-1 */
int loadEnergyNVR(ENERGY_NVRAM *pEgyNvr) {
	int i, sel = -1;
	uint32_t seq, selSeq = 0;

	for (i = 0; i < 2; i++) {
		if (!FramRead(&egyNvrChk, egyNvrOs[i], sizeof(ENERGY_NVRAM)) ||
		    checkEnergyNvrImg(&egyNvrChk, egyNvrOs[i]) < 0)
			continue;
		seq = EGY_NVR_SEQ(&egyNvrChk);
		if (sel < 0 || (int32_t)(seq - selSeq) > 0) {
			sel = i;
			selSeq = seq;
			memcpy(pEgyNvr, &egyNvrChk, sizeof(ENERGY_NVRAM));
		}
	}

	if (sel < 0) {
		/* 이전 펌웨어 배치(2번째 사본 @512) — 업데이트 후 첫 부팅 1회. 다음 storeEnergy()가 새 위치에 기록 */
		if (!FramRead(pEgyNvr, EGY_NVR_OS_LEGACY, sizeof(ENERGY_NVRAM)) ||
		    checkEnergyNvrImg(pEgyNvr, EGY_NVR_OS_LEGACY) < 0)
			return -1;
		printf(">>Energy loaded from legacy FRAM @%d (migrate) <<<\n", EGY_NVR_OS_LEGACY);
		egyNvrSlot = 1;		/* 다음 기록 → OS1 */
		egyNvrSeq  = EGY_NVR_SEQ(pEgyNvr);
		return 0;
	}

	egyNvrSlot = sel;
	egyNvrSeq  = selSeq;
	printf(">>Energy loaded from FRAM @%d (seq=%u) <<<\n", egyNvrOs[sel], (unsigned)selSeq);
	return 0;
}


int loadEnergyFs(ENERGY_NVRAM *pEgyNvr) {
	return loadOrCreateFsBlob(ENERGY_FILE, pEgyNvr, sizeof(ENERGY_NVRAM), initEnergyNvrBlob);
}


void storeEnergyFs(ENERGY_NVRAM *pEgyNvr) {
	fsFileLock();
	storeFsBlobLocked(ENERGY_FILE, pEgyNvr, sizeof(ENERGY_NVRAM));
	fsFileUnlock();
}


void storeEnergyLogFs(int id, int sel, ENERGY_LOG *pEgyLog)
{
	char path[64];

	if (id < 0 || id >= METER_CH_COUNT || pEgyLog == NULL)
		return;

	getEnergyLogFileName(id, sel, path);
	fsFileLock();
	storeFsBlobLocked(path, &pEgyLog[sel], sizeof(ENERGY_LOG));
	fsFileUnlock();
}

/* ===== 15분 슬롯 에너지 로그(egy15) — 별도 전역, 월아카이브 소스 ===== */
static void getEnergyLog15FileName(int id, int sel, char *path)
{
	sprintf(path, "%s" DIRSEP "egy15_%d_m%d.d", SYS_DIR, sel, id);
}

static void initEnergyLog15Blob(void *blob)
{
	ENERGY_LOG15 *plog = blob;
	memset(plog, 0, sizeof(ENERGY_LOG15));
	plog->magic = 0x1234abcd;
	plog->ts = sysTick1s;
}

static void writeEnergyLog15File(int id, int sel, const ENERGY_LOG15 *plog)
{
	char path[64];

	getEnergyLog15FileName(id, sel, path);
	fsFileLock();
	storeFsBlobLocked(path, plog, sizeof(ENERGY_LOG15));
	fsFileUnlock();
}

void storeEnergyLog15Fs(int id, int sel)
{
	if (id < 0 || id >= METER_CH_COUNT || sel < 0 || sel > 1)
		return;
	writeEnergyLog15File(id, sel, &egy15[id].log[sel]);
}

void loadEnergyLog15Fs(void)
{
	int id;
	char path[64];

	for (id = 0; id < METER_CH_COUNT; id++) {
		getEnergyLog15FileName(id, 0, path);
		loadOrCreateFsBlob(path, &egy15[id].log[0], sizeof(ENERGY_LOG15), initEnergyLog15Blob);
		getEnergyLog15FileName(id, 1, path);
		loadOrCreateFsBlob(path, &egy15[id].log[1], sizeof(ENERGY_LOG15), initEnergyLog15Blob);
	}
}

// energy

/* 반환 0 = FRAM 기록·검증 성공, -1 = 실패(정상 사본은 유지됨) */
int storeEnergy(void) {
	int	ret;
	egyNvr.ts = sysTick1s;
	ret = storeEnergyNVR(&egyNvr);		/* seq·crc 는 storeEnergyNVR 이 설정 */

	if (egyNvr.magic != ENERGY_NVRAM_MAGIC) {
		printf("&&& storeEnergyNVR. bad magic number(%x) &&&\n", (unsigned)egyNvr.magic);
	}
	else if (ret == 0) {
		printf("+++ store Energy @%d, seq=%u, crc=%x\n", egyNvrOs[egyNvrSlot], (unsigned)egyNvrSeq, egyNvr.crc);
	}
	return ret;
}


void checkEnergy(int id) {	
	int i;
	struct tm lto;//, ltn;

	// 마지막 기록 시간에서 달이 경과 하면 현월을 전월로 이동한다 
	uLocalTime(&egyNvr.ts, &lto);
	//localtime_r(&sysTick1s, &ltn);
	
	if (lto.tm_mon != meter[0].cntl.tod.tm_mon) {
		for (i=0; i<ENERGY_CH_COUNT; i++) {
			memcpy(&egyNvr.Ereg32_last[i], &meter[i].egy.Ereg32[EGY_PERIOD_THIS_MONTH], sizeof(ENERGY_REG32));
			memset(&egyNvr.month_wh[i], 0, sizeof(ENERGY_MONTH_WH));
			memset(&meter[i].egy.Ereg32[EGY_PERIOD_THIS_MONTH], 0, sizeof(ENERGY_REG32));
		}
		
	}	
	
	for (id=0; id<ENERGY_CH_COUNT; id++) {
		copyEreg32(id);
		copyEreg64(&meter[id].egy.Ereg64, &egyNvr.Ereg64[id]);
		printf("[[[[%d]Energy Reg : %lld, %lld, %lld]]]\n",
			id,
			EGY_TOTAL(egyNvr.Ereg64[id], EGY_MODE_KWH, EGY_SIGN_IMPORT),
			EGY_TOTAL(egyNvr.Ereg64[id], EGY_MODE_KVARH, EGY_SIGN_IMPORT),
			EGY_TOTAL(egyNvr.Ereg64[id], EGY_MODE_KVAH, EGY_SIGN_IMPORT));
	}
	storeEnergy();
}

int loadEnergy(int id) {
	int pass=0;
	
	if (loadEnergyNVR(&egyNvr) < 0)  
	{		
		printf(">>Can't load Energy from NVR ...<<\n");
#ifdef	SUPPORT_FS_ENERGY		
		if (loadEnergyFs(&egyNvr) >= 0)
			;
		else
#endif			
		{
			printf(">>Can't load Energy from FS ...<<\n");
			memset(&egyNvr, 0, sizeof(egyNvr));
			egyNvr.magic = ENERGY_NVRAM_MAGIC;
			storeEnergy();
			pass = -1;
		}
	}

	if (egyNvr.magic != ENERGY_NVRAM_MAGIC) {
		printf(">>Energy re-init (magic %x) ...<<\n", (unsigned)egyNvr.magic);
		memset(&egyNvr, 0, sizeof(egyNvr));
		egyNvr.magic = ENERGY_NVRAM_MAGIC;
		egyNvr.ts = sysTick1s;
		storeEnergy();
		pass = -1;
	}
	
	checkEnergy(id);
	return pass;
}


int loadMaxMin() {
	MAXMIN *pmm;
	FILE *fp;
	int id;

	fsFileLock();
	fp = fsSafeOpenRead(MAXMIN_FILE);

	if (fp == NULL) {
		int ok = 1;

		fsFileUnlock();
		for (id = 0; id < METER_CH_COUNT; id++)
			memset(&meter[id].maxmin, 0, sizeof(MAXMIN));
		fsFileLock();
		fp = fsSafeOpen(MAXMIN_FILE);
		if (fp == NULL) {
			fsFileUnlock();
			return -1;
		}
		for (id = 0; id < METER_CH_COUNT; id++) {
			pmm = &meter[id].maxmin;
			ok &= (fwrite(pmm, sizeof(MAXMIN), 1, fp) == 1);
		}
		ok = (fsSafeClose(MAXMIN_FILE, fp, ok) == 0);
		fsFileUnlock();
		if (!ok)
			return -1;
		printf("[[Create MaxMin File(%s)]]\n", MAXMIN_FILE);
		return 0;
	}

	for (id = 0; id < METER_CH_COUNT; id++) {
		pmm = &meter[id].maxmin;
		/* CH3: 기존 2채널 파일을 읽을 때 3번 채널 데이터가 없을 수 있으므로 기본값 처리 */
		if (fread(pmm, sizeof(MAXMIN), 1, fp) != 1) {
			memset(pmm, 0, sizeof(*pmm));
		}
	}
	
	fclose(fp);
	fsFileUnlock();
	return 0;
}

int storeMaxMin() {
	MAXMIN *pmm;
	FILE *fp;
	int id;

	int ok = 1;

	fsFileLock();
	fp = fsSafeOpen(MAXMIN_FILE);		/* [26/12/02] 공간 없으면 옛 파일 유지 */

	if (fp == NULL) {
		fsFileUnlock();
		return -1;
	}

	for (id = 0; id < METER_CH_COUNT; id++) {
		pmm = &meter[id].maxmin;
		ok &= (fwrite(pmm, sizeof(MAXMIN), 1, fp) == 1);	// 현재 max/min
	}
	ok = (fsSafeClose(MAXMIN_FILE, fp, ok) == 0);
	fsFileUnlock();
	return ok ? 0 : -1;
}

/* 나이 로테이션 기준시각의 유효범위 — 벗어나면 RTC 오독으로 보고 트림을 비활성한다.
 *  하한: RTC 미설정 상태(1970/2000/2001)에서의 언더플로·오삭제 방지.
 *  상한: ★RTC I2C 오독으로 0xFFFFFFFF 계열이 들어오면 2106-02(uint32 epoch 한계)로 해석되어
 *        cutoff가 미래가 되고, 현재 로그 전부가 '보존기간 경과'로 판정돼 일괄 삭제된다.
 *        (실제 흔적: 이 장비 FS에 qw_21060202_m0.d / ql_21060202_m0.d 잔존) */
#define LOG_TS_MIN	1600000000UL	/* 2020-09-13 */
#define LOG_TS_MAX	2500000000UL	/* 2049-03-22 */

/* [나이 로테이션] sysTick1s(현재 epoch) 기준 days일 전 날짜키(YYYYMMDD).
 *  기준시각이 유효범위 밖이면 0 반환 → 나이 트림 비활성. */
uint32_t logCutoffKeyDays(int days) {
	struct tm ltm;
	uint32_t t;

	if (sysTick1s < LOG_TS_MIN || sysTick1s > LOG_TS_MAX)
		return 0;
	t = sysTick1s - (uint32_t)days * 24u * 3600u;
	uLocalTime(&t, &ltm);	/* uLocalTime: tm_year=전체연도, tm_mon=1~12 */
	return (uint32_t)ltm.tm_year * 10000u + (uint32_t)ltm.tm_mon * 100u + (uint32_t)ltm.tm_mday;
}

/* [나이 로테이션-월] months개월 전 월키(YYYYMM). 기준시각 유효범위 밖이면 0. 에너지 월아카이브용. */
uint32_t logCutoffKeyMonths(int months) {
	struct tm ltm;
	int y, m;

	if (sysTick1s < LOG_TS_MIN || sysTick1s > LOG_TS_MAX)
		return 0;
	uLocalTime(&sysTick1s, &ltm);	/* tm_year=전체연도, tm_mon=1~12 */
	y = ltm.tm_year;
	m = ltm.tm_mon - months;
	while (m <= 0) { m += 12; y -= 1; }
	return (uint32_t)y * 100u + (uint32_t)m;
}

#ifdef HWV2
/* HWV2: 완료된 하루의 에너지 로그를 월단위 파일(\log_egy\egy<YYYYMM>_m<id>.d)로 아카이브.
 *  예산(FLASH_LOG_BUDGET_EGY) 초과 시 가장 오래된(날짜 최소) 파일부터 삭제 → 약 35일 보존. */
static unsigned long egyArchNameKey(const char *name) {
	unsigned long key;
	const char *p;
	int i;
	/* 아카이브만 인식: "egy" + YYYYMM(6자리) + "_" 형식만. 같은 접두어의 다른 파일
	 * (egy_log*, egy15_<sel>_m<id>.d 등)은 0 반환 → 트림·예산집계에서 제외.
	 * ※평면 EFS라 \system\egy15_* 도 \log_egy\egy*.d glob에 걸린다. 6자리를 정확히
	 *   요구하지 않으면 "egy15_0_m1.d"가 key=15로 파싱돼 최古 아카이브로 오인·삭제된다
	 *   (15분 에너지 로그 유실). Quality.c parseDateKey8 이 8자리를 정확히 요구하는 것과 동일 원칙.
	 * ※NOSDMEM(NOR 플랫): EGY_ARCH_FILE = LOG_EGY_DIR("egy") + '_' + "egy" 이므로 파일명이
	 *   "egy_egy202609_m1.d"처럼 디렉터리접두어 "egy_"가 앞에 붙는다. 따라서 이름 선두 고정이 아니라
	 *   "egy"+YYYYMM(6)+"_" 토큰을 탐색한다(FAT은 info.name="egy202609_m1.d"라 선두에서 즉시 매칭). */
	for (p = name; p[0] != 0; p++) {
		if (p[0] != 'e' || p[1] != 'g' || p[2] != 'y')
			continue;
		key = 0;
		for (i = 3; i <= 8; i++) {
			if (p[i] < '0' || p[i] > '9')
				break;		/* YYYYMM 6자리 미만 → 이 "egy" 토큰은 아카이브 아님 */
			key = key * 10 + (unsigned long)(p[i] - '0');
		}
		if (i == 9 && p[9] == '_')
			return key;		/* egy<YYYYMM>_m<id>.d 형식 확인 */
	}
	return 0;
}

static int findOldestEgyArch(char *oldestName, uint32_t *totalSize) {
	FINFO info;
	int found = 0;
	unsigned long oldestKey = 0xFFFFFFFFUL;
	char mask[] = CONCAT3(LOG_EGY_DIR, DIRSEP, "egy*.d");

	*totalSize = 0;
	info.fileID = 0;
	while (ffind(mask, &info) == 0) {
		unsigned long key = egyArchNameKey((const char *)info.name);
		FS_FIND_YIELD();
		if (key == 0)
			continue;		/* 평면 EFS에서 egy_log* 등이 glob에 걸려도 아카이브 아니면 제외(다른 파일 보호) */
		*totalSize += info.size;
		if (!found || key < oldestKey) {
			oldestKey = key;
			strcpy(oldestName, (const char *)info.name);
			found = 1;
		}
	}
	return found;
}

static void trimEgyArchBudget(void) {
	char oldestName[64], path[96];
	uint32_t total = 0;
	int res;

	while (findOldestEgyArch(oldestName, &total)) {
		if (total <= FLASH_LOG_BUDGET_EGY)
			break;
		fsPathFromFind(path, LOG_EGY_DIR, oldestName);
#ifdef USE_CMSIS_RTOS2
		res = fdelete(path, NULL);
#else
		res = fdelete(path);
#endif
		printf("trimEgyArch: delete %s (total=%u, res=%d)\n", path, total, res);
		if (res != 0)
			break;
	}
}

/* [나이 로테이션] 에너지 아카이브(e*) 중 날짜키 < cutoffKey 인 가장 오래된 1개 삭제(호출당 최대 1개). */
static void trimEgyArchAge(uint32_t cutoffKey) {
	char oldestName[64], path[96];
	uint32_t total = 0;
	int res;

	if (cutoffKey == 0)
		return;
	if (!findOldestEgyArch(oldestName, &total))
		return;
	if (egyArchNameKey(oldestName) >= cutoffKey)
		return;		/* 최古도 보존기간 내 → 삭제 없음 */
	fsPathFromFind(path, LOG_EGY_DIR, oldestName);
#ifdef USE_CMSIS_RTOS2
	res = fdelete(path, NULL);
#else
	res = fdelete(path);
#endif
	printf("trimEgyArchAge: delete %s (cutoff=%u, res=%d)\n", path, cutoffKey, res);
}

/* trim=1: 기록 뒤 아카이브 정리(용량·보존기간)까지 수행(부팅 경로).
 * trim=0: 기록만 — FS_task(egyIoTick)는 모든 채널 기록이 끝난 뒤 trimEgyArchDaily()로 하루 1회 정리한다.
 *  [26/11/17] 종전엔 채널마다 정리(ffind 전체 검색 3회)를 해 00:03 에 3채널 9회 검색 → FS_task 9.8초 점유,
 *  같은 LOW 의 웹이 응답 불가(LOWLAG 9764ms). SV400 수정과 동일. */
static void archiveEnergyLog15Day(int id, ENERGY_LOG15 *pDay, int trim) {
	char path[96];
	struct tm ltm;
	uint32_t ts;
	FILE *fp;

	if (pDay == NULL || pDay->ts == 0)
		return;

	ts = pDay->ts;
	uLocalTime(&ts, &ltm);

	fsFileLock();
	/* 디렉터리 확보 */
	fp = fopen(CONCAT(LOG_EGY_DIR, TEMP_FILE), "ab");
	if (fp != NULL)
		fclose(fp);

	/* 월 단위 파일에 하루치(ENERGY_LOG15, 15분 96슬롯) append — 월 바뀌면 새 파일 */
	sprintf(path, "%s%04d%02d_m%d.d", EGY_ARCH_FILE,
	        ltm.tm_year, ltm.tm_mon, id);
	fp = fopen(path, "ab");
	if (fp == NULL) {
		trimEgyArchBudget();
		fp = fopen(path, "ab");
	}
	if (fp != NULL) {
		fwrite(pDay, sizeof(ENERGY_LOG15), 1, fp);
		fclose(fp);
	}
	if (trim) {
		trimEgyArchBudget();
		trimEgyArchAge(logCutoffKeyMonths(EGY_KEEP_MONTHS));	/* 보존기간 경과 아카이브 1개 정리 */
	}
	fsFileUnlock();
}

/* 아카이브 정리 하루 1회(egyIoTick, 모든 채널 기록이 끝난 뒤 별도 루프에서).
 * step 0 = 용량 정리, 1 = 보존기간 정리 — ffind 전체 검색을 루프마다 하나씩 나눈다. */
static void trimEgyArchDaily(int step) {
	fsFileLock();
	if (step == 0)
		trimEgyArchBudget();
	else
		trimEgyArchAge(logCutoffKeyMonths(EGY_KEEP_MONTHS));
	fsFileUnlock();
}
#endif	/* HWV2 */

/* [26/11/05] 에너지 로그 파일 기록을 Metering_Task(HIGH) → FS_task(LOW)로 이관.
 *  예전: +3분마다 egy15 today 파일을 채널별로(3×~270ms), 매시 1시간 로그를, 00:03 에 월 아카이브
 *        (ffind 정리 포함)를 HIGH 에서 기록 → 그동안 SNMP 응답 0.8~0.9초 지연(타임아웃 직전).
 *  지금: 미터 태스크는 스냅샷 복사 + 비트만 세움 → FS_task 의 egyIoTick() 이 기록.
 *  (같은 스냅샷은 최소 15분 간격으로만 갱신되므로 기록 도중 덮어쓰일 일은 사실상 없다)
 *  부팅 초기화 경로(Metering_Task 진입부, 날짜 바뀐 경우 1회)는 기존대로 직접 기록. */
#define EIO_ELOG0		0x01	/* 1시간 에너지 로그 today */
#define EIO_ELOG1		0x02	/* 1시간 에너지 로그 전일 */
#define EIO_E15_0		0x04	/* egy15 today */
#define EIO_E15_1		0x08	/* egy15 전일 */
#define EIO_E15_ARCH	0x10	/* egy15 전일 → 월 아카이브(HWV2) */

static ENERGY_LOG   elogSnap[METER_CH_COUNT][2] __attribute__ ((section ("EXT_RAM"), zero_init));
static ENERGY_LOG15 e15Snap[METER_CH_COUNT][2]  __attribute__ ((section ("EXT_RAM"), zero_init));
static volatile uint8_t egyIoPending[METER_CH_COUNT];

static void egyIoDefer(int id, uint8_t kind)
{
	switch (kind) {
	case EIO_ELOG0:		elogSnap[id][0] = meter[id].elog[0]; break;
	case EIO_ELOG1:		elogSnap[id][1] = meter[id].elog[1]; break;
	case EIO_E15_0:		e15Snap[id][0] = egy15[id].log[0]; break;
	case EIO_E15_1:
	case EIO_E15_ARCH:	e15Snap[id][1] = egy15[id].log[1]; break;
	default:			return;
	}
	__disable_irq();
	egyIoPending[id] |= kind;
	__enable_irq();
}

/* FS_task 루프에서 호출.
 *  [26/11/17] 월 아카이브는 호출 1회에 1채널만 기록(나머지는 다음 루프로 미룸)하고,
 *  모든 채널이 끝나면 그다음 호출들에서 정리(trimEgyArchDaily 용량→보존기간)를 한 번씩 한다
 *  → 루프 사이(100ms 대기)에 웹 등 LOW 태스크가 돈다. */
#ifdef HWV2
static uint8_t egyArchTrimPend;		/* 0=없음, 1=용량 정리 대기, 2=보존기간 정리 대기 */
#endif

static void egyIoTick(void)
{
	int id;
	uint8_t m, carry, archDone = 0;

	for (id = 0; id < METER_CH_COUNT; id++) {
		__disable_irq();
		m = egyIoPending[id];
		carry = archDone ? (uint8_t)(m & EIO_E15_ARCH) : 0;	/* 이번 호출에 이미 1채널 아카이브 → 다음으로 */
		egyIoPending[id] = carry;
		__enable_irq();
		m &= (uint8_t)~carry;
		if (m == 0)
			continue;
		if (m & EIO_ELOG0)	storeEnergyLogFs(id, 0, elogSnap[id]);
		if (m & EIO_ELOG1)	storeEnergyLogFs(id, 1, elogSnap[id]);
		if (m & EIO_E15_0)	writeEnergyLog15File(id, 0, &e15Snap[id][0]);
		if (m & EIO_E15_1)	writeEnergyLog15File(id, 1, &e15Snap[id][1]);
#ifdef HWV2
		if (m & EIO_E15_ARCH) {
			archiveEnergyLog15Day(id, &e15Snap[id][1], 0);
			archDone = 1;
			egyArchTrimPend = 1;
		}
#endif
		meter[0].cntl.wdtTbl[Tid_Fs].count++;
	}

#ifdef HWV2
	if (egyArchTrimPend && !archDone) {
		for (id = 0; id < METER_CH_COUNT; id++)
			if (egyIoPending[id] & EIO_E15_ARCH)
				return;		/* 아직 기록할 채널이 남음 */
		trimEgyArchDaily(egyArchTrimPend - 1);
		egyArchTrimPend = (egyArchTrimPend == 1) ? 2 : 0;
		meter[0].cntl.wdtTbl[Tid_Fs].count++;
	}
#endif
}

int putEnergyLog(int id, int hix)
{
	int wF = 0;
	ENERGY_LOG *pegylog = meter[id].elog;
	ENERGY_LOG *peLog = &pegylog[0];

	if (id < 0 || id >= METER_CH_COUNT)
		return 0;

	if (peLog->ts == 0) {
		peLog->ts = meter[id].cntl.egyStartTs1D;
	}

	// delta = 현재값 - 한시간 전 값
	peLog->egy[hix].kwh      = EGY_TOTAL(meter[id].egy.Ereg32[0], EGY_MODE_KWH, EGY_SIGN_IMPORT) - meter[id].cntl.egyBuf[0];
	peLog->egy[hix].kvarh[0] = EGY_TOTAL(meter[id].egy.Ereg32[0], EGY_MODE_KVARH, EGY_SIGN_IMPORT) - meter[id].cntl.egyBuf[1];
	peLog->egy[hix].kvarh[1] = EGY_TOTAL(meter[id].egy.Ereg32[0], EGY_MODE_KVARH, EGY_SIGN_EXPORT) - meter[id].cntl.egyBuf[2];
	peLog->egy[hix].kVAh     = EGY_TOTAL(meter[id].egy.Ereg32[0], EGY_MODE_KVAH, EGY_SIGN_IMPORT) - meter[id].cntl.egyBuf[3];

	meter[id].cntl.egyBuf[0] = EGY_TOTAL(meter[id].egy.Ereg32[0], EGY_MODE_KWH, EGY_SIGN_IMPORT);
	meter[id].cntl.egyBuf[1] = EGY_TOTAL(meter[id].egy.Ereg32[0], EGY_MODE_KVARH, EGY_SIGN_IMPORT);
	meter[id].cntl.egyBuf[2] = EGY_TOTAL(meter[id].egy.Ereg32[0], EGY_MODE_KVARH, EGY_SIGN_EXPORT);
	meter[id].cntl.egyBuf[3] = EGY_TOTAL(meter[id].egy.Ereg32[0], EGY_MODE_KVAH, EGY_SIGN_IMPORT);

	// 1일이 경과하면 금일 데이터를 전일 데이터로 복사한다
	if (meter[id].cntl.egyTs1D != meter[id].cntl.tod.tm_mday) {
		meter[id].cntl.egyTs1D = meter[id].cntl.tod.tm_mday;

		memcpy(&pegylog[1], peLog, sizeof(ENERGY_LOG));	/* Modbus This/Last-day 표시용 스냅샷(월아카이브는 egy15가 담당) */
		memset(peLog, 0, sizeof(ENERGY_LOG));
		peLog->ts = meter[id].cntl.egyStartTs1D = sysTick1s;

		wF = 1;
	}

	egyIoDefer(id, EIO_ELOG0);
	if (wF == 1) {
		egyIoDefer(id, EIO_ELOG1);
	}

	return wF;
}

/* 15분 슬롯 에너지 기록 — 직전 슬롯(q) 확정 + 일 변경 처리. egy15 별도 전역(Modbus 무영향) */
void putEnergyLog15(int id, int q)
{
	ENERGY_LOG15 *pt = &egy15[id].log[0];
	uint32_t now[4];

	if (id < 0 || id >= METER_CH_COUNT || q < 0 || q >= 96)
		return;

	if (pt->ts == 0)
		pt->ts = egy15[id].dayStartTick ? egy15[id].dayStartTick : sysTick1s;

	now[0] = EGY_TOTAL(meter[id].egy.Ereg32[0], EGY_MODE_KWH,   EGY_SIGN_IMPORT);
	now[1] = EGY_TOTAL(meter[id].egy.Ereg32[0], EGY_MODE_KVARH, EGY_SIGN_IMPORT);
	now[2] = EGY_TOTAL(meter[id].egy.Ereg32[0], EGY_MODE_KVARH, EGY_SIGN_EXPORT);
	now[3] = EGY_TOTAL(meter[id].egy.Ereg32[0], EGY_MODE_KVAH,  EGY_SIGN_IMPORT);

	/* 직전 15분 슬롯 = 15분간 EGY_TOTAL 델타(정확, 4값) */
	pt->egy[q].kwh      = now[0] - egy15[id].buf[0];
	pt->egy[q].kvarh[0] = now[1] - egy15[id].buf[1];
	pt->egy[q].kvarh[1] = now[2] - egy15[id].buf[2];
	pt->egy[q].kVAh     = now[3] - egy15[id].buf[3];

	egy15[id].buf[0] = now[0];
	egy15[id].buf[1] = now[1];
	egy15[id].buf[2] = now[2];
	egy15[id].buf[3] = now[3];

	/* 일 변경 → 전일 스냅샷 후 리셋. 아카이브는 energy_scan에서 +3분 뒤(정각 부하 분산) */
	if (egy15[id].dayMday != (uint32_t)meter[id].cntl.tod.tm_mday) {
		egy15[id].dayMday = meter[id].cntl.tod.tm_mday;
		memcpy(&egy15[id].log[1], pt, sizeof(ENERGY_LOG15));
#ifdef HWV2
		egy15[id].pendArch = 1;
#endif
		egyIoDefer(id, EIO_E15_1);			/* 전일 파일 보존(리부팅 대비, 일 1회) */
		memset(pt, 0, sizeof(ENERGY_LOG15));
		pt->magic = 0x1234abcd;
		pt->ts = egy15[id].dayStartTick = sysTick1s;
	}
	/* today 파일 flash 저장은 energy_scan에서 정각+2분에 수행(demand 15분 버스트와 분리) */
}


/* [26/11/16] 전력량 증분 타당성 검사(정격 기반).
 *  ADE9000 EGY_TIME=7999(1초), EP_CFG EGY_LD_ACCM → 에너지 레지스터는 매 1초분으로 덮어씀 → 1회 증분 = 1초 에너지.
 *  상별 |Wh|·|varh|·|VAh| ×3600(=1초 평균 W/var/VA) 이 정격 상한 vnorm × CT1 × EGY_SPIKE_K 를 넘으면
 *  SPI 읽기 오류·전원 이상 등에 의한 비정상 값으로 보고 해당 1초 증분(전 상·전 모드)을 0 처리한다.
 *  같은 초과가 EGY_SPIKE_PERSIST 초 연속이면 실제 부하(또는 정격 설정 오류)로 간주해 통과시킨다
 *  — 정격 오설정 시 전력량이 계속 누락되는 것 방지. 진단: egySpikeCnt(폐기 횟수), 콘솔 로그.
 *  CNTL_DATA(METER_DEF 오버레이) 크기 변경을 피하려고 별도 전역으로 둔다. */
#define EGY_SPIKE_K			3.0f	/* 상한 여유: 과전압·CT 과부하 포함 */
#define EGY_SPIKE_PERSIST	3		/* 연속 초과 N초 → 실제값으로 통과 */
uint32_t egySpikeCnt[METER_CH_COUNT];
static uint16_t egySpikeRun[METER_CH_COUNT];

/* 반환 1 = 이번 1초 증분 폐기 */
static int checkEnergySpike(int id, METER_EH_REGS *ereg)
{
	float	lim = (float)db.pt[id].vnorm * (float)db.ct[id].CT1 * EGY_SPIKE_K;	/* 상당 W */
	float	v, vmax = 0;
	int32_t	raw[3];
	int		i, k;

	for (i=0; i<3; i++) {
		if (meter[id].cntl.I[i] == 0)
			continue;		/* energy_scan 과 동일: 무전류 상은 0 처리되므로 제외 */
		if (i == 1 && (db.pt[id].wiring == WM_3LL3CT || db.pt[id].wiring == WM_3LL2CT ||
		               db.pt[id].wiring == WM_1LL2CT))
			continue;		/* 2CT 계열: 2상 미사용 */
		raw[0] = ereg[i].wh;
		raw[1] = ereg[i].varh;
		raw[2] = ereg[i].vah;
		for (k=0; k<3; k++) {
			v = fabsf(scaleEnergy(id, raw[k])) * 3600.0f;
			if (v > vmax) vmax = v;
		}
	}

	if (vmax <= lim) {
		egySpikeRun[id] = 0;
		return 0;
	}

	if (egySpikeRun[id] < 0xffff)
		egySpikeRun[id]++;
	if (egySpikeRun[id] >= EGY_SPIKE_PERSIST) {
		if (egySpikeRun[id] == EGY_SPIKE_PERSIST)
			printf("[EGY] M%d over-limit sustained %ds -> accepted (%.0f > %.0f W/ph, check vnorm/CT1)\n",
				id, EGY_SPIKE_PERSIST, (double)vmax, (double)lim);
		return 0;
	}

	egySpikeCnt[id]++;
	printf("[EGY] M%d spike discarded: %.0f > %.0f W/ph (cnt=%u)\n",
		id, (double)vmax, (double)lim, (unsigned)egySpikeCnt[id]);
	return 1;
}

// 1초 마다 호출
void energy_scan(int id, METER_EH_REGS *ereg, ENERGY_NVRAM *pEgyNvr) {
	//static int initF=0;
	float	dval,freq;
	float	dtP_ph[3], dtQ_ph[3], dtS_ph[3];
	int32_t	wh, varh, vah, es[3];
	int		i, ewF=0, wF=0, spike;
	uint16_t phnoload;
	struct tm lto;//, ltn;
	DEMAND *pdm;

	if (id < 0 || id >= METER_CH_COUNT)
		return;
	pdm = &meter[id].dm;
	
	//최초 읽는 energy register는 쓰레기 값이 들어있으므로 버린다.
	if (meter[id].cntl.energyInit==0){
		meter[id].cntl.energyInit=1;
		return ;
	}

//	//online이 아니면 읽은 전력량을 초기화한다
//	if(meter[id].cntl.online==0){
//		return;
//		//memset(pchip->energy, 0, sizeof(pchip->energy));
//	}

	
	//유효전력, 무효전력
	// dval : 3상 적산전력 합 계산
	
	spike = checkEnergySpike(id, ereg);		/* 1 = 비정상 증분 → 이번 1초 전력량 0 */

	es[0] = es[1] = es[2] = 0;
	for (i=0; i<3; i++) {
		wh   = (spike || meter[id].cntl.I[i] == 0) ? 0 : ereg[i].wh;
		varh = (spike || meter[id].cntl.I[i] == 0) ? 0 : ereg[i].varh;
		vah  = (spike || meter[id].cntl.I[i] == 0) ? 0 : ereg[i].vah;
		
		meter[id].cntl.wh[i]   = wh;
		meter[id].cntl.varh[i] = varh;
		meter[id].cntl.vah[i]  = vah;
		
		//wiring모드에 따라 불 필요한 항목 지운다		
		switch(db.pt[id].wiring){
		//1CT: 슬롯 0/1/2 가 각각 독립 단상 피더 → 상별 전력량 유지 (2026-10-16 stash, 옛 '2,3 지움' 삭제)

		//2CT:2제거
		case WM_3LL3CT:	// 2017-9-26 (추가)
		case WM_3LL2CT:
		case WM_1LL2CT:
			if (i == 1) wh = varh = vah = 0;
			break;
		}
		
		//total energy
		if(db.ct[id].ct_dir[i]){
			wh = -wh;
			varh = -varh;
		}
		
		es[0] += wh;
		es[1] += varh;
		es[2] += vah;

		dtP_ph[i] = scaleEnergy(id, wh);
		dtQ_ph[i] = scaleEnergy(id, varh);
		if (db.pt[id].wiring == WM_3LL3CT || db.pt[id].wiring == WM_3LL2CT)
			dtS_ph[i] = scaleEnergy(id, vah) * SQRT_3 / 2;
		else
			dtS_ph[i] = scaleEnergy(id, vah);
	}
	
	// 2017-10-11, 각 상별로 개별적으로 누적하면 3P3W, PF=0.5 이하에서 누적 문제 발생한다
	//noload,16-10-12
	meter[id].cntl.dtP = scaleEnergy(id, es[0]);
	meter[id].cntl.dtQ = scaleEnergy(id, es[1]);		
	if (db.pt[id].wiring == WM_3LL3CT || db.pt[id].wiring == WM_3LL2CT)  
		meter[id].cntl.dtS = scaleEnergy(id,es[2])*SQRT_3/2;
	else
		meter[id].cntl.dtS = scaleEnergy(id,es[2]);

	// demand interval 계산
	meter[id].cntl.mInterval++;
	meter[id].cntl.mInterval15m++;
	// demand 적산
	updateDemandI(id);
	
	// 예측 수요전력, 기존누적값, 현재 변화율을 가지고 계산한다 
	updatePredictDemand(id, meter[id].cntl.dtP);	
	
	incEnergy(meter[id].cntl.dtP, meter[id].cntl.dmdP);
	incEnergy(meter[id].cntl.dtQ, meter[id].cntl.dmdQ);
	incEnergy(meter[id].cntl.dtS, meter[id].cntl.dmdS);
	
	// 15분 전용 demand 수집
	incEnergy(meter[id].cntl.dtP, meter[id].cntl.dmdP15m);
		
	// 현재까지 누적된 값을 가지고 수요전력 계산
	updatePresentDemand(id);	
		
	// 지정된 주기 수집
	if (meter[id].cntl.dmdTs != sysTickDemand) {
		wF = updateMaxDemand(id);	
		meter[id].cntl.dmdTs = sysTickDemand;		
		meter[id].cntl.dmdStartTs = sysTick1s;
		meter[id].cntl.mInterval = 0;
	}
	
	// 15분 단위 수집
	if (meter[id].cntl.dmdTs15m != sysTick15m) {
		meter[id].cntl.dmdEndTs15m = sysTick1s;			
		// 시간이 변경될 경우 문제의 소지 있다
		//pdm->DD_P_15 = meter[id].cntl.dmdP15m[0]*4*960/(meter[id].cntl.dmdEndTs15m - meter[id].cntl.dmdStartTs15m);	
		pdm->DD_P_15 = meter[id].cntl.dmdP15m[0]*4*960/meter[id].cntl.mInterval15m;
		meter[id].cntl.dmdP15m[0] = 0;		
		
		putDemandBin(id, pdm->DD_P_15, meter[id].cntl.dmdStartTs15m);		
		
		meter[id].cntl.dmdTs15m = sysTick15m;		
		meter[id].cntl.dmdStartTs15m = sysTick1s;
		meter[id].cntl.mInterval15m = 0;
		wF++;
	}
	
	// 1시간에 마다 전력량 데이터 기록
	if (meter[id].cntl.egyTs1H != meter[id].cntl.tod.tm_hour) {
		//storeEnergyFs(pEgyNvr);
		// 1시간 에너지 로그 갱신한다
		putEnergyLog(id, meter[id].cntl.egyTs1H);
		meter[id].cntl.egyTs1H = meter[id].cntl.tod.tm_hour;
	}

	// 15분 clock 슬롯 에너지 기록(egy15 별도 전역 — Modbus 무영향, :00/:15/:30/:45 정렬)
	{
		int q15 = meter[id].cntl.tod.tm_hour * 4 + meter[id].cntl.tod.tm_min / 15;	/* 0..95 */
		if ((uint32_t)q15 != egy15[id].lastQ) {
			putEnergyLog15(id, egy15[id].lastQ);	/* 직전 슬롯 확정(RAM 누적) */
			egy15[id].lastQ = q15;
		}
	}
	// today 파일 flash 저장: 정각에서 2분 비켜 기록(demand 15분 flash 버스트와 분리 → 동시 flash 활동↓)
	if (egy15[id].lastQstore != egy15[id].lastQ && (meter[id].cntl.tod.tm_min % 15) >= 2) {
		egyIoDefer(id, EIO_E15_0);
		egy15[id].lastQstore = egy15[id].lastQ;
	}
#ifdef HWV2
	// 일 변경 3분 뒤 전일 egy15를 월아카이브에 저장(자정 정각 태스크 집중 분산)
	if (egy15[id].pendArch &&
	    (uint32_t)(sysTick1s - egy15[id].dayStartTick) >= 180) {
		egyIoDefer(id, EIO_E15_ARCH);
		egy15[id].pendArch = 0;
	}
#endif

	
	if (meter[id].cntl.rstDemand == 0x1234) {
		meter[id].cntl.rstDemand = 0;
		resetDemand(id, 0);
		storeDemandDefer(id);
	}
	else if (wF) {
		storeDemandDefer(id);
	}
		
	// Total / 상별 에너지 누적
	for (i = 0; i < 3; i++) {
		ewF += updateEhGrp(id, EGY_MODE_KWH, EGY_GRP_PH_A + i, dtP_ph[i]);
		ewF += updateEhGrp(id, EGY_MODE_KVARH, EGY_GRP_PH_A + i, dtQ_ph[i]);
		ewF += updateEhGrp(id, EGY_MODE_KVAH, EGY_GRP_PH_A + i, dtS_ph[i]);
	}
	ewF += updateEh(id, EGY_MODE_KWH, meter[id].cntl.dtP);
	ewF += updateEh(id, EGY_MODE_KVARH, meter[id].cntl.dtQ);
	ewF += updateEh(id, EGY_MODE_KVAH, meter[id].cntl.dtS);
	
	// 월 변경 검사
	uLocalTime(&pEgyNvr->ts, &lto);
	if (lto.tm_mon != meter[0].cntl.tod.tm_mon) {
		printf("+++ copy this month energy to last month ...\n");
		for (i=0; i<ENERGY_CH_COUNT; i++) {
			memcpy(&egyNvr.Ereg32_last[i], &meter[i].egy.Ereg32[EGY_PERIOD_THIS_MONTH], sizeof(ENERGY_REG32));
			memcpy(&meter[i].egy.Ereg32[EGY_PERIOD_LAST_MONTH], &egyNvr.Ereg32_last[i], sizeof(ENERGY_REG32));
			memset(&egyNvr.month_wh[i], 0, sizeof(ENERGY_MONTH_WH));
			memset(&meter[i].egy.Ereg32[EGY_PERIOD_THIS_MONTH], 0, sizeof(ENERGY_REG32));
		}
		ewF += (1<<3);
	}	
	// 전력량 지운다 	
	if (meter[id].cntl.rstEgy == 0x1234) {
		printf("+++ clear energy ...\n");
		meter[id].cntl.rstEgy = 0;
		memset(&egyNvr.Ereg64[id], 0, sizeof(ENERGY_REG64));
		memset(&egyNvr.month_wh[id], 0, sizeof(ENERGY_MONTH_WH));
		memset(&egyNvr.Ereg32_last[id], 0, sizeof(ENERGY_REG32));
		memset(&meter[id].cntl.Ereg, 0, sizeof(meter[id].cntl.Ereg));
		memset(&meter[id].egy.Ereg32, 0, sizeof(meter[id].egy.Ereg32));
		copyEreg64(&meter[id].egy.Ereg64, &egyNvr.Ereg64[id]);
		ewF += (1<<3);
	}

	// 에너지 편집 적용(웹 Energy Edit): 미러(Ereg32) → nvram(egyNvr) 역복사(RAM만 반영).
	//  clear energy 명령(7473)의 값으로 구분: 0x1234=클리어, 0x5678=편집적용.
	//  ★FLASH(FRAM) 저장은 여기서 하지 않는다 — 영속화는 Main Setting/Command/Save Set(7449)에서만
	//    storeEnergy()로 수행(설정 저장과 동일 흐름). Save Set 전 리부팅하면 편집 폐기됨.
	if (meter[id].cntl.rstEgy == 0x5678) {
		printf("+++ apply energy edit M%d (RAM only, persist on Save Set) ...\n", id);
		meter[id].cntl.rstEgy = 0;
		applyEregEdit(id);
	}


	/* [저장 스로틀] 전력량 변화(ewF!=0)는 dirty 표시만, 실제 FRAM 저장은 5분마다 1회.
	   단 월변경/클리어(ewF bit3)는 중요·희소 이벤트라 즉시 저장. 채널 루프서 첫 통과 채널이
	   전 채널 저장 후 egyLastSave 갱신 → 같은 5분창 내 다른 채널은 재저장 안 함(중복 로그 제거). */
	if (ewF != 0) egyDirty = 1;
	if (egyDirty && saveLockEnergy == 0) {
		if ((ewF & (1<<3)) || (uint32_t)(sysTick1s - egyLastSave) >= EGY_SAVE_SEC) {
			for (i=0; i<ENERGY_CH_COUNT; i++) copyEreg32(i);
			if (storeEnergy() == 0) {
				egyDirty = 0;
				egyLastSave = sysTick1s;
			}
			else {
				/* FRAM 기록 실패(전원 이상 등) → dirty 유지, EGY_SAVE_RETRY_SEC 뒤 재시도 */
				egyLastSave = sysTick1s - (EGY_SAVE_SEC - EGY_SAVE_RETRY_SEC);
			}
		}
	}

// energy write test	
//	copyEreg32(pEgyNvr);		
//	storeEnergy(pEgyNvr);
}

void updateEventCount(int mask, uint32_t *ec) {
	int i, mp=0;
	
	for (i=0; i<3; i++) {
		if (mask & (1<<i)) {
			ec[i]++;
			mp++;
		}
	}	
	
	if (mp > 1) {
		ec[3]++;
	}
}

// MeterScan Task에서 Volt. event를 전송하기 위해 사용한다 
// 이벤트 보유 기간: 월 -> 년으로 변경
static ITIC_LOG  _iticlog[METER_CH_COUNT];

static void getEventFifoFileName(int id, char *path) {
	if (id > 0) {
		sprintf(path, "%s" DIRSEP "elog%s_fifo_m%d.d", EVENT_DIR, ALOG_VER, id);
	}
	else {
		strcpy(path, EVENT_FIFO_FILE);
	}
}

/* 이벤트 FIFO 헤더 검증 — 손상 파일의 head.count가 고정배열 elog[]에 OOB 쓰기를
 *  유발해 부팅 HardFault/무한 홀딩되는 것을 방지. loadAlarmLog/alarmFifoHeaderOk 와 동일.
 *  writer magic: meter.c 'ff' 경로 = 0x1234abcd */
#define EVENT_FIFO_MAGIC	0x1234abcd
static int eventFifoHeaderOk(const EVENT_U *elog, long fsize)
{
	int n;

	if (elog == NULL || fsize < (long)sizeof(EVENT_U))
		return 0;
	if (elog->head.magic != EVENT_FIFO_MAGIC)
		return 0;
	n = elog->head.count;
	if (n < 0 || n > N_EVENT_FIFO)
		return 0;
	if (elog->head.fr < 0 || elog->head.fr > N_EVENT_FIFO)
		return 0;
	return (fsize >= (long)sizeof(EVENT_U) * (long)(1 + n));
}

int loadEventFifo(int id)
{
	FILE *fp;
	char path[64];
	EVENT_U elog;
	EVENT_FIFO *pEvtFifo;
	int i;

	if (id < 0 || id >= METER_CH_COUNT)
		return -1;

	pEvtFifo = &meter[id].eventFifo;

	getEventFifoFileName(id, path);
	fsFileLock();
	memset(pEvtFifo, 0, sizeof(*pEvtFifo));
	fp = fsSafeOpenRead(path);
	if (fp != NULL) {
		long fsize;

		if (fseek(fp, 0, SEEK_END) == 0) {
			fsize = ftell(fp);
			rewind(fp);
		} else {
			fsize = -1;
		}
		if (fread(&elog, sizeof(elog), 1, fp) != 1 ||
		    !eventFifoHeaderOk(&elog, fsize)) {
			/* 손상 헤더 → 파일 삭제 + RAM 초기화 (무한 부팅행 방지) */
			fclose(fp);
#ifdef USE_CMSIS_RTOS2
			(void)fdelete(path, NULL);
#else
			(void)fdelete(path);
#endif
			memset(pEvtFifo, 0, sizeof(*pEvtFifo));
			printf("---> purge invalid event fifo M%d: %s\n", id, path);
		}
		else {
			int n = elog.head.count;

			for (i = 0; i < n; i++) {
				if (fread(&pEvtFifo->elog[i], sizeof(EVENT_U), 1, fp) != 1)
					break;
			}
			if (i != n) {
				fclose(fp);
#ifdef USE_CMSIS_RTOS2
				(void)fdelete(path, NULL);
#else
				(void)fdelete(path);
#endif
				memset(pEvtFifo, 0, sizeof(*pEvtFifo));
				printf("---> purge truncated event fifo M%d: %s\n", id, path);
			}
			else {
				pEvtFifo->count = (uint16_t)n;
				pEvtFifo->fr = (uint16_t)n;
				fclose(fp);
			}
		}
	}
	fsFileUnlock();

	fetchEvent(id, 3);
	fetchItic(id, 3);
	fetchItic2(id, 3);
	return 0;
}
//
int pushEvent(int id, PQ_EVENT_INFO *pInf) {
	ITIC_LOG *pilog=&_iticlog[id];
	EVENT_Q *pevQ = &meter[id].eventQ;
	EVENT_FIFO *pEvtFifo = &meter[id].eventFifo;
	FS_MSG fsmsg;
	int i, os, year, woY;
	
	pilog->type = pInf->type;
	pilog->startTs = pInf->startTs/1000;
	pilog->msec = pInf->startTs%1000;
	
	// Dur 필드는 u16(ms). 65535ms 이상(주로 long interruption)은 65535로 클램프 — wrap/초인코딩 방지
	i = (pInf->endTs - pInf->startTs);
	pilog->duration = (i >= 65535) ? 65535 : i;
	pilog->mask = pInf->mask;
	
// 2020-4-3, TrV, TrC 추가	
//	전압 전류 스케일 따로 적용
//	for (i=0; i<3; i++) {
//		pelog->level[i] = (pInf->type == E_OC) ? scaleIrms(pInf->Val[i]) : scaleVrms(pInf->Val[i]);
//	}

	//  이벤트 타일별 전압 전류 스케일 따로 적용
	switch (pInf->type) {
		case E_SAG:
		case E_lINTR:
		case E_sINTR:
		case E_SWELL:
			for (i=0; i<3; i++) {
				pilog->level[i] = scaleVrms(id, pInf->Val[i]);
			}	
			pilog->norm = db.pt[id].PT1;
			break;
			
		case E_OC:
			for (i=0; i<3; i++) {
				pilog->level[i] = scaleIrms(id, pInf->Val[i]);	// 값
			}	
			pilog->norm = db.ct[id].CT1;
			break;
		
		case E_TrV:
			for (i=0; i<3; i++) {
				pilog->level[i] = scaleVWave(pInf->Val[i]);	// 값
			}	
			pilog->norm = db.pt[id].PT1;
			break;
		case E_TrC:
			for (i=0; i<3; i++) {
				pilog->level[i] = scaleCWave(pInf->Val[i]);	// 값
			}	
			pilog->norm = db.ct[id].CT1;
			break;
	}		


	//
	// 주간리포트에 이벤트 추가
	//
	// pilog에서 norm을 제외하고 복사한다
	// 2025-3-18, eventQ에 append 하기전에 범위 확인한다
	if (pevQ->count < N_EVENT_Q) {
		memcpy(&pevQ->eq[pevQ->count], pilog, sizeof(EVENT_LOG));
		pevQ->count++;
	}
	else {
		printf("@@@ eventQ[%d] Full ...\n", id);
	}
	

	// 월단위 이벤트 로그에 추가
	sprintf(fsmsg.fname, "%s%04d%02d.d", EVENT_LIST_FILE, meter[id].cntl.tod.tm_year, meter[id].cntl.tod.tm_mon);
	//sprintf(fsmsg.fname, "%s%04d.d", EVENT_LIST_FILE, meter[id].cntl.tod.tm_year);
	strcpy(fsmsg.mode, "ab");
	fsmsg.pbuf = (uint8_t *)pilog;	// 전역변수 만 쓸 수 있다
	fsmsg.size = sizeof(EVENT_LOG);	/* 아카이브는 EVENT_LOG(24B): trim/report(qw)/storeEventLog와 정합 (ITIC_LOG 앞 24B=EVENT_LOG, norm 제외) */
	putFsQ(&fsmsg);

	// event FIFO File에 추가
	getEventFifoFileName(id, fsmsg.fname);
	strcpy(fsmsg.mode, "ff");
	fsmsg.argv = (EVENT_LOG_CAP << 8) | (id & 0xff);	/* ff 핸들러가 id로 RAM eventFifo 스냅샷을 wb 재기록 */
	fsmsg.pbuf = (uint8_t *)pilog;	// 전역변수 만 쓸 수 있다
	fsmsg.size = sizeof(*pilog);
	putFsQ(&fsmsg);
	
	// Event FiFo에 추가한다
	memcpy(&pEvtFifo->elog[pEvtFifo->fr], pilog, sizeof(*pilog));	
	if (pEvtFifo->count < EVENT_LOG_CAP) {
		pEvtFifo->count++;
		if (++pEvtFifo->fr >= EVENT_LOG_CAP) pEvtFifo->fr = 0;
	}
	else {
		// Full 발생하면, fr, re 모두 이동한다
		if (++pEvtFifo->re >= EVENT_LOG_CAP) pEvtFifo->re = 0;
		if (++pEvtFifo->fr >= EVENT_LOG_CAP) pEvtFifo->fr = 0;
	}
	
	// 현재 이벤트 페이지 갱신한다
	fetchEvent(id, 0);
	fetchItic(id, 0);
	fetchItic2(id, 0);
	
	printf("pushEvent(%d,%d.%d), itic count=%d\n", pilog->type, pilog->startTs, pilog->msec, pEvtFifo->count);
#if 1
	{
		switch (pInf->type) {
			case E_OC:
				assertEventOutput(meter[id].pqevt[0].do_action, 1);
				break;
			case E_SAG:
				assertEventOutput(meter[id].pqevt[1].do_action, 1);
				break;
			case E_SWELL:
				assertEventOutput(meter[id].pqevt[2].do_action, 1);
				break;						
			case E_sINTR:
			case E_lINTR:
				assertEventOutput(meter[id].pqevt[3].do_action, 1);
				break;			
			case E_TrV:
				assertEventOutput(meter[id].pqevt[4].do_action, 1);
				break;			
			case E_TrC:
				assertEventOutput(meter[id].pqevt[5].do_action, 1);
				break;							
		}		
	}
#endif

}

// 이벤트 FiFo를 지운다
void clearEventList(int id) {
	FS_MSG fsmsg;
	EVENT_LIST *pelist = &meter[id].elist;
	EVENT_FIFO *pEvtFifo = &meter[id].eventFifo;
	
	memset(&meter[id].pqEvtCnt, 0, sizeof(meter[id].pqEvtCnt));
	memset(pelist, 0, sizeof(*pelist));
	memset(pEvtFifo, 0, sizeof(*pEvtFifo));
	//sprintf(fsmsg.fname, "%s%04d%02d.d", EVENT_LIST_FILE, meter[id].cntl.tod.tm_year, meter[id].cntl.tod.tm_mon);
	//sprintf(fsmsg.fname, "%s%04d.d", EVENT_LIST_FILE, meter[id].cntl.tod.tm_year);
	
	
	getEventFifoFileName(id, fsmsg.fname);
	strcpy(fsmsg.mode, "rm");
	fsmsg.pbuf = (uint8_t *)NULL;
	fsmsg.size = 0;
	putFsQ(&fsmsg);
}

/* Modbus ITIC 목록(itic/itic2) RAM 초기화 — clear ITIC 명령(0x1234) per-CH */
void clearIticListData(int id)
{
	if (id < 0 || id >= METER_CH_COUNT)
		return;

	memset(&meter[id].itic, 0, sizeof(meter[id].itic));
	memset(&meter[id].itic2, 0, sizeof(meter[id].itic2));
}

//
//
//

#if 0	/* [통합] Energy_Task는 Metering_Task로 통합됨(롤백 대비 보존). */
void Energy_Task(void *arg)
{
   uint32_t notificationValue;
   int	id=0;

	// demand/energy time stamp 초기화 — 전 활성채널 (초기화가 id=0에만 적용되어 m1/m2가
	//  조기 롤오버로 부분 아카이브를 만들던 버그 수정). 날짜/시각은 Task 시작 시 확실히
	//  유효한 meter[0].cntl.tod 를 공유해 사용(전 채널 동일 클럭, app_main에서 m0→전채널 복사).
	for (id = 0; id < ACTIVE_METER_CH_COUNT; id++) {
		// demand time stamp 초기화
		meter[id].cntl.dmdTs = sysTickDemand;
		meter[id].cntl.dmdTs15m = sysTick15m;
		//meter[id].cntl.dmdTs1H = meter[id].cntl.tod.tm_hour;
		meter[id].cntl.dmdStartTs = sysTick1s;
		meter[id].cntl.dmdStartTs15m = sysTick1s;

		// energy log
		meter[id].cntl.egyTs1H = meter[0].cntl.tod.tm_hour;
		meter[id].cntl.egyTs1D = meter[0].cntl.tod.tm_mday;
		meter[id].cntl.egyStartTs1D = sysTick1s;

		// 15분 슬롯 에너지(egy15) — 기준선/추적자 초기화(Ereg32는 loadEnergy에서 유효)
		egy15[id].lastQ = meter[0].cntl.tod.tm_hour * 4 + meter[0].cntl.tod.tm_min / 15;
		egy15[id].lastQstore = egy15[id].lastQ;	/* 부팅 직후 불필요 저장 방지(다음 슬롯 +2분에 첫 저장) */
		egy15[id].dayMday = meter[0].cntl.tod.tm_mday;
		egy15[id].dayStartTick = sysTick1s;
		egy15[id].pendArch = 0;
		egy15[id].buf[0] = EGY_TOTAL(meter[id].egy.Ereg32[0], EGY_MODE_KWH,   EGY_SIGN_IMPORT);
		egy15[id].buf[1] = EGY_TOTAL(meter[id].egy.Ereg32[0], EGY_MODE_KVARH, EGY_SIGN_IMPORT);
		egy15[id].buf[2] = EGY_TOTAL(meter[id].egy.Ereg32[0], EGY_MODE_KVARH, EGY_SIGN_EXPORT);
		egy15[id].buf[3] = EGY_TOTAL(meter[id].egy.Ereg32[0], EGY_MODE_KVAH,  EGY_SIGN_IMPORT);
		// 부팅 시 로드된 today가 지난 날짜면 → 아카이브 후 리셋(과거일이 오늘 슬롯과 섞이지 않게)
		if (egy15[id].log[0].ts) {
			struct tm lt0;
			uint32_t t0 = egy15[id].log[0].ts;
			uLocalTime(&t0, &lt0);
			if (lt0.tm_mday != meter[0].cntl.tod.tm_mday || lt0.tm_mon != meter[0].cntl.tod.tm_mon) {
				memcpy(&egy15[id].log[1], &egy15[id].log[0], sizeof(ENERGY_LOG15));
#ifdef HWV2
				archiveEnergyLog15Day(id, &egy15[id].log[1], 1);
				storeEnergyLog15Fs(id, 1);
#endif
				memset(&egy15[id].log[0], 0, sizeof(ENERGY_LOG15));
				egy15[id].log[0].magic = 0x1234abcd;
				egy15[id].log[0].ts = sysTick1s;
				storeEnergyLog15Fs(id, 0);
			}
		}
	}
	id = 0;
	
//	initEnergyLog();
	_enableTaskMonitor(Tid_Energy, 50);
		
	while (pcntl->runFlag) {
#ifdef __FREERTOS		
		xTaskNotifyWait(0, 0xFFFFFFFF, &notificationValue, portMAX_DELAY);
#else
		os_evt_wait_and(0x1, 0xffff);
#endif
#ifdef WV_QCAP
		while (g_wfbQuiet) osDelayTask(5);	/* 조용창: 파형 캡처 중엔 양보 */
#endif
		for (id=0; id<ACTIVE_METER_CH_COUNT; id++) {
			meter[0].cntl.wdtTbl[Tid_Energy].count++;
		
			//printf("tick : %d\n", sysTick32);
			if (ade9000[id].efr != ade9000[id].ere) {
				energy_scan(id, ade9000[id].energy[ade9000[id].ere], &egyNvr);
				ade9000[id].ere ^= 1;
			}
		}
	}

	printf("Energy_Task stopped ...\n");
#ifdef __FREERTOS
	vTaskSuspend(NULL);
#else
	os_evt_wait_and(0xffff, 0xffff);
#endif
}
#endif	/* #if 0 Energy_Task(통합됨) */


/* ─────────────────────────────────────────────────────────────────────────────
 * [통합] Metering_Task(HIGH) — 기존 RMSLog_Task + PostScan_Task + Energy_Task 통합.
 *   RTX(CMSIS-RTOS v1) 경로만 살림(__FREERTOS 미정의). notify는 tid_metering 단일:
 *     0x01 RMS capture, 0x02 energy scan, 0x04 post rms, 0x08 post pwr, 0x10 post thd.
 *   os_evt_wait_or(0x1F, 100)로 5비트 OR + 100ms 타임아웃(폴링성 rmslog/post 유지).
 *   처리는 수신 이벤트 비트가 아닌 기존 내부 플래그/조건으로 판별(torn-notify 안전).
 *   한 루프 안 순서: (1)RMS 캡처+게이트 → (2)PostScan calc/alarm/maxmin/publish
 *                    → (3)energy scan → (4)copySimpleMap(500ms). publish는 calc 후.
 * ───────────────────────────────────────────────────────────────────────────── */
/* [통합] Metering_Task가 아래(파일 뒤쪽)에 정의된 alarm/sag/swell 헬퍼를 호출하므로
 *  암시적 선언(implicit decl) 충돌 방지를 위한 전방 선언. 정의는 기존 위치 그대로. */
void resetAlarm(int id);
int  checkSagCond(int id);
int  checkSwellCond(int id);

void Metering_Task(void *arg)
{
	int id = 0;
	int bF[METER_CH_COUNT];		/* [RMSLog] CH별 Buffer Ready 래치 */
	int smpDiv = 0;				/* [PostScan] SMP_MAP 500ms 분주 */

	/* ── [Energy] 시작 초기화: demand/energy/egy15 타임스탬프 전 활성채널 + 부팅 롤오버 아카이브 ──
	 *  (id=0에만 적용되어 m1/m2가 조기 롤오버로 부분 아카이브를 만들던 버그 수정 유지) */
	for (id = 0; id < ACTIVE_METER_CH_COUNT; id++) {
		// demand time stamp 초기화
		meter[id].cntl.dmdTs = sysTickDemand;
		meter[id].cntl.dmdTs15m = sysTick15m;
		//meter[id].cntl.dmdTs1H = meter[id].cntl.tod.tm_hour;
		meter[id].cntl.dmdStartTs = sysTick1s;
		meter[id].cntl.dmdStartTs15m = sysTick1s;

		// energy log
		meter[id].cntl.egyTs1H = meter[0].cntl.tod.tm_hour;
		meter[id].cntl.egyTs1D = meter[0].cntl.tod.tm_mday;
		meter[id].cntl.egyStartTs1D = sysTick1s;

		// 15분 슬롯 에너지(egy15) — 기준선/추적자 초기화(Ereg32는 loadEnergy에서 유효)
		egy15[id].lastQ = meter[0].cntl.tod.tm_hour * 4 + meter[0].cntl.tod.tm_min / 15;
		egy15[id].lastQstore = egy15[id].lastQ;	/* 부팅 직후 불필요 저장 방지(다음 슬롯 +2분에 첫 저장) */
		egy15[id].dayMday = meter[0].cntl.tod.tm_mday;
		egy15[id].dayStartTick = sysTick1s;
		egy15[id].pendArch = 0;
		egy15[id].buf[0] = EGY_TOTAL(meter[id].egy.Ereg32[0], EGY_MODE_KWH,   EGY_SIGN_IMPORT);
		egy15[id].buf[1] = EGY_TOTAL(meter[id].egy.Ereg32[0], EGY_MODE_KVARH, EGY_SIGN_IMPORT);
		egy15[id].buf[2] = EGY_TOTAL(meter[id].egy.Ereg32[0], EGY_MODE_KVARH, EGY_SIGN_EXPORT);
		egy15[id].buf[3] = EGY_TOTAL(meter[id].egy.Ereg32[0], EGY_MODE_KVAH,  EGY_SIGN_IMPORT);
		// 부팅 시 로드된 today가 지난 날짜면 → 아카이브 후 리셋(과거일이 오늘 슬롯과 섞이지 않게)
		if (egy15[id].log[0].ts) {
			struct tm lt0;
			uint32_t t0 = egy15[id].log[0].ts;
			uLocalTime(&t0, &lt0);
			if (lt0.tm_mday != meter[0].cntl.tod.tm_mday || lt0.tm_mon != meter[0].cntl.tod.tm_mon) {
				memcpy(&egy15[id].log[1], &egy15[id].log[0], sizeof(ENERGY_LOG15));
#ifdef HWV2
				archiveEnergyLog15Day(id, &egy15[id].log[1], 1);
				storeEnergyLog15Fs(id, 1);
#endif
				memset(&egy15[id].log[0], 0, sizeof(ENERGY_LOG15));
				egy15[id].log[0].magic = 0x1234abcd;
				egy15[id].log[0].ts = sysTick1s;
				storeEnergyLog15Fs(id, 0);
			}
		}
	}
	id = 0;

	memset(bF, 0, sizeof(bF));
	_enableTaskMonitor(Tid_Metering, 50);

	while (pcntl->runFlag) {
		int ledAlmCount = 0;

#ifdef __FREERTOS
		uint32_t notificationValue;
		xTaskNotifyWait(0, 0xFFFFFFFF, &notificationValue, pdMS_TO_TICKS(100));
#else
		os_evt_wait_or(0x1F, 100);	/* 5비트 OR + 100ms 타임아웃(폴링 주기 보장) */
#endif
#ifdef WV_QCAP
		while (g_wfbQuiet) osDelayTask(5);	/* 조용창: 파형 캡처 중엔 양보 */
#endif
		meter[0].cntl.wdtTbl[Tid_Metering].count++;

		/* ── (1) [RMSLog 몫] fast-RMS 캡처 + Buffer Ready 판정 ── */
		for (id = 0; id < ACTIVE_METER_CH_COUNT; id++) {
			if (rmsWin[id].fr != rmsWin[id].re) {
				if (bF[id]) {
					RMSCapture(id, rmsWin[id].re);
					if (++rmsWin[id].re >= N_FASTRMS_BUF)
						rmsWin[id].re = 0;
				}
				else {
					/* 10 프레임 이상 쌓이면 해당 CH 캡처 시작 */
					if (rmsWin[id].fr > 10) {
						bF[id] = 1;
						printf("[Buffer Ready M%d]\n", id);
					}
				}
			}
		}
		/* 통신 게이트: 활성 CH 전부 Buffer Ready([Buffer Ready M#], fr>10=bF) 시 허용.
		   [A안] 부분고장(1칩 실패)도 web/Modbus로 진단 가능하도록 10초 타임아웃 폴백:
		   전 칩 준비 or 10초 경과 시 통신 허용(실패 칩은 0/무효 보고). 정상=즉시, 부분고장=10초 후. */
		if (!g_meterReady) {
			static uint32_t rdyWait = 0;	/* 100ms 단위 대기 카운트 */
			int _rdy = 1;
			for (id = 0; id < ACTIVE_METER_CH_COUNT; id++)
				if (!bF[id]) { _rdy = 0; break; }
			if (_rdy || ++rdyWait >= 100) {	/* 전 칩 준비 or 100×100ms=10초 타임아웃 */
				g_meterReady = 1;
				if (_rdy) {
					printf("[Meter Ready - web/modbus enabled]\n");
				} else {
					int msk = 0, k;
					for (k = 0; k < ACTIVE_METER_CH_COUNT; k++) if (bF[k]) msk |= (1 << k);
					printf("[Meter Ready - TIMEOUT 10s, partial bF mask=0x%x]\n", msk);
				}
			}
		}

		/* ── (2) [PostScan 몫] rms/pwr/thd calc + alarm + max/min + snapshot ── */
		for (id = 0; id < ACTIVE_METER_CH_COUNT; id++) {
			MAXMIN *pmmId = &meter[id].maxmin;

			// 1초 단위로 호출 (5번의 10/12 cycle 마다 호출된다)
			if (meter[id].cntl.rmsCalcF) {
				meter[id].cntl.rmsCalcF = 0;
				calcRmsAngle(id);

	#ifdef _CHIP_SAG_SWELL
				if (!meter[id].cntl.sagEn) {
					if (checkSagCond(id)) {
						printf("Enable Sag ...\n");
						meter[id].cntl.sagEn = 1;
					}
				}
				if (!meter[id].cntl.swellEn) {
					if (checkSwellCond(id)) {
						printf("Enable Swell ...\n");
						meter[id].cntl.swellEn = 1;
					}
				}
	#endif
				meter[id].meter.utc = sysTick1s;
			}

			// 1s
			if (meter[id].cntl.pwrCalcF) {
				meter[id].cntl.pwrCalcF = 0;
				calcPower(id);

				if (meter[id].cntl.rstAlmList == 0x1234) {
					meter[id].cntl.rstAlmList = 0;
					resetAlarm(id);
					storeAlarmStatus(id);
					deleteAlarmLog(id);
					snmpTrapAlarmReset(id);		/* storeAlarmLog를 안 거치므로 리셋 Trap 별도 */
//					Board_LED_Off(1);				// alarm off
				}
#if 1
				else if (alarmProc(id) > 0) {
					meter[id].alarm.updateTs = sysTick32;
					storeAlarmStatus(id);
				}
#endif
				ledAlmCount += meter[id].alarm.almCount;
			}

			// 1s
			if (meter[id].cntl.thdCalcF) {
				meter[id].cntl.thdCalcF = 0;
				calcTHD(id);
			}

			// Max/Min 자동 초기화 주기 판정(26/11/20) → 아래 rstMaxMin 경로로 지움
			checkMaxMinItv(id);
			// demand 지운다
			if (meter[id].cntl.rstMaxMin == 0x1234) {
				meter[id].cntl.rstMaxMin = 0;

				memset(pmmId, 0, sizeof(MAXMIN));
				pmmId->rstTime = sysTick1s;
				storeMaxMin();
			}

			if (pmmId->fr != pmmId->re) {
				pmmId->ts = sysTick1s;
				pmmId->re = pmmId->fr;
				mmDirty = 1;			/* RAM 극값 갱신됨 → flash 저장 대기(즉시 재기록 금지) */
			}
			/* [FAT처닝수정] max/min flash 저장은 MM_SAVE_SEC(15분)마다만. 노이즈로 미세 새 극값이
			   생길 때마다 storeMaxMin(fopen"wb"=파일 통째 재기록)하면 0x100000(FAT)/0x110000 상시
			   소거 → M0 파형/THD 교란. RAM 추적은 계속, 리셋(rstMaxMin)은 위에서 즉시 저장 유지. */
			if (mmDirty && (uint32_t)(sysTick1s - mmLastSave) >= MM_SAVE_SEC) {
				mmDirty = 0;
				mmLastSave = sysTick1s;
				storeMaxMin();
			}

			/* 계측(METERING) 스냅샷 발행: 이 채널의 계산이 끝난 직후 원자적으로 교체.
			   Modbus 읽기가 라이브 meter[].meter 대신 완결 스냅샷을 보게 하여
			   품질 flash write 블로킹 중에도 torn read(garbage) 방지. */
			publishMeterSnap(id);
		}
		Board_LED_Set(LED_STS, ledAlmCount);

		/* ── (3) [Energy 몫] energy scan ── */
		for (id = 0; id < ACTIVE_METER_CH_COUNT; id++) {
			if (ade9000[id].efr != ade9000[id].ere) {
				energy_scan(id, ade9000[id].energy[ade9000[id].ere], &egyNvr);
				ade9000[id].ere ^= 1;
			}
		}

		ethDiagSample();
		/* [26/11/16] SPI 읽기 검증 통계 10분 주기 — retry/fail 이 늘었을 때만 출력(현장 버스 품질 확인용) */
		if ((uint32_t)(sysTick1s - spiCrcRptTs) >= 600) {
			spiCrcRptTs = sysTick1s;
			spiCrcReport(0);
		}

		/* ── (4) SMP_MAP(#1,2,3 Simple) 갱신: 100ms 웨이크 × 5 = 500ms ── */
		if (++smpDiv >= 5) {
			smpDiv = 0;
			copySimpleMap();
		}
	}

	// reboot가 set되면
	printf("Metering_Task stopped ...\n");
#ifdef __FREERTOS
	vTaskSuspend(NULL);
#else
	os_evt_wait_and(0xffff, 0xffff);
#endif
}


#if 0	/* [통합] RMSLog_Task는 Metering_Task로 통합됨(롤백 대비 보존). */
void RMSLog_Task(void *arg)
{
	int id, bF[METER_CH_COUNT];
	uint32_t ulNotificationValue;

	memset(bF, 0, sizeof(bF));
	_enableTaskMonitor(Tid_Rmslog, 50);
	
	while (1) {
#ifdef __FREERTOS		
		xTaskNotifyWait(0, 0xFFFFFFFF, &ulNotificationValue, portMAX_DELAY);
#else
		os_evt_wait_and(0x1, 0xffff);
#endif		
		meter[0].cntl.wdtTbl[Tid_Rmslog].count++;
#ifdef WV_QCAP
		while (g_wfbQuiet) osDelayTask(5);	/* 조용창: 파형 캡처 중엔 양보 */
#endif

		for (id = 0; id < ACTIVE_METER_CH_COUNT; id++) {
			if (rmsWin[id].fr != rmsWin[id].re) {
				if (bF[id]) {
					RMSCapture(id, rmsWin[id].re);
					if (++rmsWin[id].re >= N_FASTRMS_BUF)
						rmsWin[id].re = 0;
				}
				else {
					/* 10 프레임 이상 쌓이면 해당 CH 캡처 시작 */
					if (rmsWin[id].fr > 10) {
						bF[id] = 1;
						printf("[Buffer Ready M%d]\n", id);
					}
				}
			}
		}
		/* 통신 게이트: 활성 CH 전부 Buffer Ready([Buffer Ready M#], fr>10=bF) 시 허용.
		   [A안] 부분고장(1칩 실패)도 web/Modbus로 진단 가능하도록 10초 타임아웃 폴백:
		   전 칩 준비 or 10초 경과 시 통신 허용(실패 칩은 0/무효 보고). 정상=즉시, 부분고장=10초 후. */
		if (!g_meterReady) {
			static uint32_t rdyWait = 0;	/* 100ms 단위 대기 카운트 */
			int _rdy = 1;
			for (id = 0; id < ACTIVE_METER_CH_COUNT; id++)
				if (!bF[id]) { _rdy = 0; break; }
			if (_rdy || ++rdyWait >= 100) {	/* 전 칩 준비 or 100×100ms=10초 타임아웃 */
				g_meterReady = 1;
				if (_rdy) {
					printf("[Meter Ready - web/modbus enabled]\n");
				} else {
					int msk = 0, k;
					for (k = 0; k < ACTIVE_METER_CH_COUNT; k++) if (bF[k]) msk |= (1 << k);
					printf("[Meter Ready - TIMEOUT 10s, partial bF mask=0x%x]\n", msk);
				}
			}
		}
      osDelayTask(100);
	}
}
#endif	/* #if 0 RMSLog_Task(통합됨) */


// 전압이 sag 시작 조건(모든 전압이 sag limit 보다 커야한다)
int checkSagVolt(int id) {
	int i, ret=1;
	float	level = db.pt[id].vnorm*meter[id].pqevt[PQE_SAG].level/100.;
	
	for (i=0; i<3; i++) {
		if (meter[id].cntl.U[i] < level) {	// level 보다 작으면 false
			ret = 0;
			break;
		}
	}		
	return ret;
}

int checkSagCond(int id) {
	return (meter[id].pqevt[PQE_SWELL].nCyc > 0 && checkSagVolt(id));
}

int checkSwellVolt(int id) {
	int i, ret=1;
	float	level = db.pt[id].vnorm*meter[id].pqevt[PQE_SWELL].level/100.;
	
	for (i=0; i<3; i++) {
		if (meter[id].cntl.U[i] > level) {	// level 보다 크면 false
			ret = 0;
			break;
		}
	}			
	return ret;
}

int checkSwellCond(int id) {
	return (meter[id].pqevt[PQE_SWELL].nCyc > 0 && checkSwellVolt(id));
}


// alarm status, alarm list를 지운다 
void resetAlarm(int id) {
	int i;
	ALARM_STATUS *palmId = &meter[id].alarm;
	ALARM_LIST *plist = &meter[id].alist;
	
	// clear alarm status
	// 2025-3-20, alarm count만 지운다 
	for (i=0; i<32; i++) {
		palmId->st[i].count = 0;
	}
	palmId->fr = palmId->re = palmId->almCount = 0;
	palmId->resetTs = palmId->updateTs = sysTick1s;
	
	// clear alarm list
	memset(plist, 0, sizeof(ALARM_LIST));	
}


/* [26/11/20] Max/Min 자동 초기화 주기 etc.maxminItv(맵 _261120): 0=None, 1=Daily, 2=Weekly, 3=Monthly.
 *  종전 함수는 호출처가 없어 무동작이었고 Weekly(요일 변화=매일)·Monthly(기준을 요일로 저장=매초) 버그가 있었음.
 *  경계는 로컬 달력(UTC+TZ_SEC). Weekly 는 PQ Report Start Day(pqRpt.startDay, 0=일~6=토) 0시.
 *  주기 키가 바뀌면 rstMaxMin=0x1234 — 수동 Clear(7820+CH)와 같은 경로로 지우고 즉시 저장.
 *  시각 미설정(LOG_TS_MIN 이전)·부팅 첫 판정·설정 변경 직후는 기준 키만 잡고 지우지 않는다. */
static uint32_t maxMinKey(int itv)
{
	uint32_t d;
	struct tm t;
	int sd;

	if (sysTick1s < LOG_TS_MIN)
		return 0;
	d = (sysTick1s + (uint32_t)TZ_SEC) / 86400u;	/* 로컬 날짜 번호(1970-01-01 = 0, 목요일 → 요일 = (d+4)%7) */
	switch (itv) {
	case 1:	/* Daily — 로컬 날짜 */
		return d + 1;
	case 2:	/* Weekly — Start Day 요일 0시마다 바뀌는 주 번호 */
		sd = meter[0].pqRpt.startDay;
		if (sd < 0 || sd > 6) sd = 0;
		return (d + 11u - (uint32_t)sd) / 7u + 1;
	case 3:	/* Monthly — 로컬 연·월 */
		uLocalTime(&sysTick1s, &t);
		return (uint32_t)t.tm_year * 12u + (uint32_t)t.tm_mon;
	}
	return 0;	/* 0=None(또는 범위 밖) */
}

/* 1초마다 채널별 호출(Metering 루프, rstMaxMin 처리 직전). 반환 1 = 이번에 초기화 요청 */
int checkMaxMinItv(int id)
{
	static int8_t lastItv[METER_CH_COUNT] = { -1, -1
#if METER_CH_COUNT > 2
		, -1
#endif
	};
	int itv = db.etc.maxminItv;
	uint32_t k = maxMinKey(itv);

	if (id < 0 || id >= METER_CH_COUNT)
		return 0;
	if (k == 0 || itv != lastItv[id] || meter[id].cntl.maxminTs == 0) {
		lastItv[id] = (int8_t)itv;
		meter[id].cntl.maxminTs = k;		/* 기준만 잡음 */
		return 0;
	}
	if (k != meter[id].cntl.maxminTs) {
		meter[id].cntl.maxminTs = k;
		meter[id].cntl.rstMaxMin = 0x1234;
		printf("[MAXMIN] M%d auto reset (itv=%d)\n", id, itv);
		return 1;
	}
	return 0;
}

#if 0	/* [통합] PostScan_Task는 Metering_Task로 통합됨(롤백 대비 보존). */
void PostScan_Task(void *arg)
{
	int id=0;
   	uint32_t notificationValue;
	int smpDiv=0;

	_enableTaskMonitor(Tid_PostScan, 50);
	
	while(pcntl->runFlag) {
		int ledAlmCount = 0;

#ifdef __FREERTOS		
		xTaskNotifyWait(0, 0xFFFFFFFF, &notificationValue, pdMS_TO_TICKS(100));
#else
		os_evt_wait_or(0xf, 100);
#endif		
#ifdef WV_QCAP
		while (g_wfbQuiet) osDelayTask(5);	/* 조용창: 파형 캡처 중엔 양보 */
#endif
		for (id=0; id<ACTIVE_METER_CH_COUNT; id++) {
			MAXMIN *pmmId = &meter[id].maxmin;

			meter[0].cntl.wdtTbl[Tid_PostScan].count++;
			
			// 1초 단위로 호출 (5번의 10/12 cycle 마다 호출된다)
			if (meter[id].cntl.rmsCalcF) {
				meter[id].cntl.rmsCalcF = 0;
				calcRmsAngle(id);

	#ifdef _CHIP_SAG_SWELL			
				if (!meter[id].cntl.sagEn) {
					if (checkSagCond(id)) {
						printf("Enable Sag ...\n");
						meter[id].cntl.sagEn = 1;
					}
				}
				if (!meter[id].cntl.swellEn) {
					if (checkSwellCond(id)) {
						printf("Enable Swell ...\n");
						meter[id].cntl.swellEn = 1;
					}
				}			
	#endif			
				meter[id].meter.utc = sysTick1s;
			}
			
			// 1s
			if (meter[id].cntl.pwrCalcF) {
				meter[id].cntl.pwrCalcF = 0;
				calcPower(id);
				
				if (meter[id].cntl.rstAlmList == 0x1234) {
					meter[id].cntl.rstAlmList = 0;
					resetAlarm(id);
					storeAlarmStatus(id);
					deleteAlarmLog(id);
					snmpTrapAlarmReset(id);		/* storeAlarmLog를 안 거치므로 리셋 Trap 별도 */
//					Board_LED_Off(1);				// alarm off
				}
#if 1
				else if (alarmProc(id) > 0) {
					meter[id].alarm.updateTs = sysTick32;
					storeAlarmStatus(id);
				}
#endif
				ledAlmCount += meter[id].alarm.almCount;
			}
			
			// 1s
			if (meter[id].cntl.thdCalcF) {
				meter[id].cntl.thdCalcF = 0;
				calcTHD(id);
			}
			
			// Max/Min 자동 초기화 주기 판정(26/11/20) → 아래 rstMaxMin 경로로 지움
			checkMaxMinItv(id);
			// demand 지운다
			if (meter[id].cntl.rstMaxMin == 0x1234) {
				meter[id].cntl.rstMaxMin = 0;

				memset(pmmId, 0, sizeof(MAXMIN));
				pmmId->rstTime = sysTick1s;
				storeMaxMin();
			}
			
			if (pmmId->fr != pmmId->re) {
				pmmId->ts = sysTick1s;
				pmmId->re = pmmId->fr;
				mmDirty = 1;			/* RAM 극값 갱신됨 → flash 저장 대기(즉시 재기록 금지) */
			}
			/* [FAT처닝수정] max/min flash 저장은 MM_SAVE_SEC(15분)마다만. 노이즈로 미세 새 극값이
			   생길 때마다 storeMaxMin(fopen"wb"=파일 통째 재기록)하면 0x100000(FAT)/0x110000 상시
			   소거 → M0 파형/THD 교란. RAM 추적은 계속, 리셋(rstMaxMin)은 위에서 즉시 저장 유지. */
			if (mmDirty && (uint32_t)(sysTick1s - mmLastSave) >= MM_SAVE_SEC) {
				mmDirty = 0;
				mmLastSave = sysTick1s;
				storeMaxMin();
			}

			/* 계측(METERING) 스냅샷 발행: 이 채널의 계산이 끝난 직후 원자적으로 교체.
			   Modbus 읽기가 라이브 meter[].meter 대신 완결 스냅샷을 보게 하여
			   품질 flash write 블로킹 중에도 torn read(garbage) 방지. */
			publishMeterSnap(id);
		}
		Board_LED_Set(LED_STS, ledAlmCount);

		// SMP_MAP(#1,2,3 Simple) 갱신: 100ms 웨이크 × 5 = 500ms
		if (++smpDiv >= 5) {
			smpDiv = 0;
			copySimpleMap();
		}
	}
	
	// reboot가 set되면
	printf("PostScan_Task stopped ...\n");
#ifdef __FREERTOS
	vTaskSuspend(NULL);
#else
	os_evt_wait_and(0xffff, 0xffff);
#endif
}
#endif	/* #if 0 PostScan_Task(통합됨) */


#if 0		// 채널 분리 이전 ITIC FIFO 보조 함수 보관 블록(현재 경로에서 호출되지 않음)
/* Legacy ITIC FIFO load/clear helpers (pre per-channel event FIFO design).
 * Kept as reference only; runtime path now uses meter[id].eventFifo directly. */
#endif

void Meter0_Task(void *param)
{
	uint32_t stat, ldata;
	uint16_t wdata;
	int i, tc, rc, temp, id=0;
	METER_DEF *_pmeter = &meter[0];
	
	printf("[task Meter#0 started ...\n");
	printf("sizeof(METER_DEF) = %d\n", sizeof(METER_DEF));
	printf("meter:%d, %d\n", ((uint32_t)&_pmeter->meter - (uint32_t)_pmeter)/2, sizeof(_pmeter->meter)/2);
	printf("egy:  %d, %d\n", ((uint32_t)&_pmeter->egy - (uint32_t)_pmeter)/2, sizeof(_pmeter->egy)/2);
	printf("dm:   %d, %d\n", ((uint32_t)&_pmeter->dm - (uint32_t)_pmeter)/2, sizeof(_pmeter->dm)/2);
	printf("vq:   %d, %d\n", ((uint32_t)&_pmeter->vq - (uint32_t)_pmeter)/2, sizeof(_pmeter->vq)/2);
	printf("rpt:  %d, %d\n", ((uint32_t)&_pmeter->rpt - (uint32_t)_pmeter)/2, sizeof(_pmeter->rpt)/2);
	printf("hd:   %d, %d\n", ((uint32_t)&_pmeter->hd - (uint32_t)_pmeter)/2, sizeof(_pmeter->hd)/2);
	printf("ithd: %d, %d\n", ((uint32_t)&_pmeter->interhd - (uint32_t)_pmeter)/2, sizeof(_pmeter->interhd)/2);
	printf("mm:   %d, %d\n", ((uint32_t)&_pmeter->maxmin - (uint32_t)_pmeter)/2, sizeof(_pmeter->maxmin)/2);
	printf("alarm:%d, %d\n", ((uint32_t)&_pmeter->alarm - (uint32_t)_pmeter)/2, sizeof(_pmeter->alarm)/2);
	printf("alist:%d, %d\n", ((uint32_t)&_pmeter->alist - (uint32_t)_pmeter)/2, sizeof(_pmeter->alist)/2);
	printf("elist:%d, %d\n", ((uint32_t)&_pmeter->elist - (uint32_t)_pmeter)/2, sizeof(_pmeter->elist)/2);
	printf("pqec: %d, %d\n", ((uint32_t)&_pmeter->pqEvtCnt - (uint32_t)_pmeter)/2, sizeof(_pmeter->pqEvtCnt)/2);
	printf("wv:   %d, %d\n", ((uint32_t)&_pmeter->wv - (uint32_t)_pmeter)/2, sizeof(_pmeter->wv)/2);
	printf("log:  %d, %d\n", ((uint32_t)&_pmeter->log - (uint32_t)_pmeter)/2, sizeof(_pmeter->log)/2);
	printf("elog: %d, %d\n", ((uint32_t)&_pmeter->elog - (uint32_t)_pmeter)/2, sizeof(_pmeter->elog)/2);
	printf("dlog: %d, %d\n", ((uint32_t)&_pmeter->dlog - (uint32_t)_pmeter)/2, sizeof(_pmeter->dlog)/2);
	printf("itic: %d, %d\n", ((uint32_t)&_pmeter->itic - (uint32_t)_pmeter)/2, sizeof(_pmeter->itic)/2);
	printf("itic2:%d, %d\n", ((uint32_t)&_pmeter->itic2 - (uint32_t)_pmeter)/2, sizeof(_pmeter->itic2)/2);
//	printf("pqevt:%d, %d\n", ((uint32_t)&_pmeter->pqevt - (uint32_t)_pmeter)/2, sizeof(_pmeter->pqevt)/2);
	printf("PQE:      %d, %d\n", ((uint32_t)&_pmeter->pqevt - (uint32_t)_pmeter)/2, sizeof(_pmeter->pqevt)/2);
	printf("TVC:      %d, %d\n", ((uint32_t)&_pmeter->transient - (uint32_t)_pmeter)/2, sizeof(_pmeter->transient)/2);
	printf("rcrd:     %d, %d\n", ((uint32_t)&_pmeter->rcrd - (uint32_t)_pmeter)/2, sizeof(_pmeter->rcrd)/2);
	printf("trend:    %d, %d\n", ((uint32_t)&_pmeter->trend - (uint32_t)_pmeter)/2, sizeof(_pmeter->trend)/2);
	printf("pqRpt:    %d, %d\n", ((uint32_t)&_pmeter->pqRpt - (uint32_t)_pmeter)/2, sizeof(_pmeter->pqRpt)/2);
	printf("almSet:   %d, %d\n", ((uint32_t)&_pmeter->almSet - (uint32_t)_pmeter)/2, sizeof(_pmeter->almSet)/2);

	printf("iom:  %d, %d\n", ((uint32_t)&_pmeter->iom - (uint32_t)_pmeter)/2, sizeof(_pmeter->iom)/2);
	printf("info: %d, %d\n", ((uint32_t)&_pmeter->info - (uint32_t)_pmeter)/2, sizeof(_pmeter->info)/2);
	printf("set:  %d, %d\n", ((uint32_t)&_pmeter->setting - (uint32_t)_pmeter)/2, sizeof(_pmeter->setting)/2);
	printf("cmds :%d, %d\n", ((uint32_t)&_pmeter->cmds - (uint32_t)_pmeter)/2, sizeof(_pmeter->cmds)/2);
	printf("evtfifo:%d, %d\n", ((uint32_t)&_pmeter->eventFifo - (uint32_t)_pmeter)/2, sizeof(_pmeter->eventFifo)/2);
	printf("almfifo:%d, %d\n", ((uint32_t)&_pmeter->alarmFifo - (uint32_t)_pmeter)/2, sizeof(_pmeter->alarmFifo)/2);
	printf("cntl: %d, %d\n", ((uint32_t)&_pmeter->cntl - (uint32_t)_pmeter)/2, sizeof(_pmeter->cntl)/2);
	printf("cal:  %d, %d\n", ((uint32_t)&_pmeter->cal - (uint32_t)_pmeter)/2, sizeof(_pmeter->cal)/2);
	printf("qdLog:%d, %d\n", ((uint32_t)&_pmeter->qdLog - (uint32_t)_pmeter)/2, sizeof(_pmeter->qdLog)/2);
	printf("evtQ: %d, %d\n", ((uint32_t)&_pmeter->eventQ - (uint32_t)_pmeter)/2, sizeof(_pmeter->eventQ)/2);
	printf("db:   %d, %d\n", ((uint32_t)&_pmeter->db - (uint32_t)_pmeter)/2, sizeof(_pmeter->db)/2);
	printf("almCnt:%d, %d\n", ((uint32_t)&_pmeter->almCnt - (uint32_t)_pmeter)/2, sizeof(_pmeter->almCnt)/2);

	printf("comm:     %d, %d\n", ((uint32_t)&_pmeter->setting.comm - (uint32_t)&_pmeter->setting)/2, sizeof(_pmeter->setting.comm)/2);
	printf("PT[0]:    %d, %d\n", ((uint32_t)&_pmeter->setting.pt[0] - (uint32_t)&_pmeter->setting)/2, sizeof(_pmeter->setting.pt[0])/2);
	printf("PT[]:     %d, %d\n", ((uint32_t)&_pmeter->setting.pt - (uint32_t)&_pmeter->setting)/2, sizeof(_pmeter->setting.pt)/2);
	printf("CT[0]:    %d, %d\n", ((uint32_t)&_pmeter->setting.ct[0] - (uint32_t)&_pmeter->setting)/2, sizeof(_pmeter->setting.ct[0])/2);
	printf("CT[]:     %d, %d\n", ((uint32_t)&_pmeter->setting.ct - (uint32_t)&_pmeter->setting)/2, sizeof(_pmeter->setting.ct)/2);
	printf("ETC:      %d, %d\n", ((uint32_t)&_pmeter->setting.etc - (uint32_t)&_pmeter->setting)/2, sizeof(_pmeter->setting.etc)/2);
	printf("iom:      %d, %d\n", ((uint32_t)&_pmeter->setting.iom - (uint32_t)&_pmeter->setting)/2, sizeof(_pmeter->setting.iom)/2);

	printf("egyNvr:   %d\n", sizeof(ENERGY_NVRAM));
	printf("egyLog:   %d\n", sizeof(ENERGY_LOG));
	printf("demand:   %d\n", sizeof(DEMAND));
	
	
	
	memset(&wQ[id], 0, sizeof(wQ[id]));
	wQ[id].hs = 0;	// 8ksps
	
	wbFFT8k[id].fr = wbFFT8k[id].re = 0;

	initADE9000(id);

	/* SPI 실패 시 5초 간격으로 재시도 */
	while (!getAdeStatus(id)->online) {
		printf("[M%d] ADE9000 offline - retry %d in 5s (fail=%d, chipId=0x%08x)\n",
		       id, getAdeStatus(id)->retryCount,
		       getAdeStatus(id)->failCount, getAdeStatus(id)->chipId);
		osDelayTask(5000);
		initADE9000(id);
	}
	
	initTransientTrigger(id);

	ExtINTR_Init(0, 0, 0);	// PINT0, EINT0, active low
	ExtINTR_Enable(0);	// PINT0
	//os_itv_set(5);
	
	/* PQ/FlashFS: M0에서만 직렬 init (M1/M2 동시 FS 접근 방지)
	 * [26/12/14] 조각화된 NOR 에서는 fopen 이 파일 기록을 오래 훑어(DIR 6초 실측) REALTIME 인 이 태스크가
	 *  수 초 CPU 를 점유 → LED 태스크(HHIGH)의 외부 WDT kick 이 끊겨 부팅마다 리셋(재부팅 반복, .125 실측).
	 *  FS 초기화 동안만 LOW 로 낮춰 WDT kick·웹 등이 돌게 하고, 끝나면 REALTIME 으로 되돌린다. */
	os_tsk_prio_self(OS_TASK_PRIORITY_LOW);
	initPQHeader(0);
#ifndef CH1
	initPQHeader(1);
#ifdef CH3
	initPQHeader(2);
#endif
#endif
	os_tsk_prio_self(OS_TASK_PRIORITY_REALTIME);	/* app_main.c Meter0 생성 우선순위 */

	_enableTaskMonitor(Tid_Meter, 50);
	
	while (1) {
		meter[0].cntl.wdtTbl[Tid_Meter].count++;
		
		meter_scan(id);
//		os_dly_wait(1000);
	}
}

/* ─────────────────────────────────────────────────────────────────────────
 * Meter12_Task — SSP1 공유 칩(M1, M2)을 단일 스레드로 통합(W3, 버스별 스레드)
 *
 * [설계] M0=SSP0 전용(Meter0_Task 유지), M1·M2=SSP1 공유 → 한 스레드에서만
 *        SSP1을 접근하게 하여 W2의 락 제거를 안전하게 만든다. 3칩/2버스.
 *
 * [IRQ/wait] meterIrqSvc는 M1→0x1, M2→0x2 로 tid_meter[1](=이 태스크)에 통보한다(26/11/06 분리).
 *   루프는 0x1|0x2 를 OR 대기하고 도착한 칩만 meter_scan_proc(id)로 처리한다(26/11/09).
 *     · [단일 0x1 의 문제, 11/06 [IRQPH] 확정] 두 칩 IRQ가 200us 이내로 겹치면 통보가
 *       합쳐져 ZX timeout·lag late·파형 스파이크.
 *     · [고정순서 meter_scan(1)→(2)의 문제, 11/06~09 로그 확정] M2가 M1보다 앞서는 위상에서
 *       M2를 최대 16ms 늦게 읽고(pgLag 매 IRQ 증가) 짝 복귀 순간 M2 스파이크.
 *   칩별 50ms 동안 통보가 없으면 timeout 출력 후 처리(기존 meter_scan 동작 유지).
 *
 * [태스크 모니터] 하나만 등록(Tid_Meter2 사용). Tid_Meter3는 이제 놀게 된다
 *   (M2 전용 태스크가 사라졌으므로 WDT 슬롯 미사용).
 * ───────────────────────────────────────────────────────────────────────── */
extern void irqPhaseDiagInit(void);
extern void irqPhaseDiagTick(void);
#define METER12_ZX_TMO_MS	50	/* M1/M2 칩별 통보 없음 판정(ms) — ade9000.c METER_SCAN2_ZX_TMO_MS 와 동일 */

void Meter12_Task(void *param) {
	printf("[task Meter#12 started ...\n");

	/* ── M1(id=1) 초기화 ── */
	memset(&wQ[1], 0, sizeof(wQ[1]));
	wbFFT8k[1].fr = wbFFT8k[1].re = 0;
	initADE9000(1);
	/* SPI 실패 시 5초 간격으로 재시도 */
	while (!getAdeStatus(1)->online) {
		printf("[M%d] ADE9000 offline - retry %d in 5s (fail=%d, chipId=0x%08x)\n",
		       1, getAdeStatus(1)->retryCount,
		       getAdeStatus(1)->failCount, getAdeStatus(1)->chipId);
		osDelayTask(5000);
		initADE9000(1);
	}
	ExtINTR_Init(1, 2, 0);	// PINT1, EINT2
	ExtINTR_Enable(1);		// PINT1

#ifdef CH3
	/* ── M2(id=2) 초기화 ── */
	memset(&wQ[2], 0, sizeof(wQ[2]));
	wbFFT8k[2].fr = wbFFT8k[2].re = 0;
	initADE9000(2);
	/* SPI 실패 시 5초 간격으로 재시도 */
	while (!getAdeStatus(2)->online) {
		printf("[M%d] ADE9000 offline - retry %d in 5s (fail=%d, chipId=0x%08x)\n",
		       2, getAdeStatus(2)->retryCount,
		       getAdeStatus(2)->failCount, getAdeStatus(2)->chipId);
		osDelayTask(5000);
		initADE9000(2);
	}
	/* CH3: M2 IRQ0 -> EINT3, PINT2 채널 사용 */
	ExtINTR_Init(2, 3, 0);	// PINT2, EINT3
	ExtINTR_Enable(2);		// PINT2
#endif

	/* WDT 모니터는 하나만 등록. Tid_Meter3는 미사용(놀게 됨). */
	_enableTaskMonitor(Tid_Meter2, 50);
	irqPhaseDiagInit();		/* [진단 26/11/06] M1·M2 IRQ 위상차(ade9000.c IRQ_PHASE_DIAG) */

	/* [26/11/09] 0x1|0x2 OR 대기 → 도착한 칩만 처리. 고정순서 meter_scan(1)→(2)는 위상이 0을
	 * 지나 M2 IRQ가 M1보다 앞서면 M2를 직전 IRQ와 짝지어 (16ms-위상차)+M1처리 만큼 늦게 읽었고,
	 * 위상차≈M1처리시간(~2.3ms)에서 짝이 복귀하며 쓰는 중 절반을 읽어 M2 파형 스파이크(~2.5h 주기). */
	{
		uint64_t last1 = sysTick64, last2 = sysTick64, now;
		uint16_t ev;
#ifdef __FREERTOS
		uint32_t nv;
#endif
		while (1) {
			meter[0].cntl.wdtTbl[Tid_Meter2].count++;
			irqPhaseDiagTick();		/* 1분마다 [IRQPH] 출력 (IRQ_PHASE_DIAG=0이면 빈 함수) */
			ev = 0;
#ifdef __FREERTOS
			nv = 0;
			if (xTaskNotifyWait(0, 0x3, &nv, pdMS_TO_TICKS(METER12_ZX_TMO_MS)) != 0) ev = (uint16_t)(nv & 0x3);
#else
			if (os_evt_wait_or(0x3, METER12_ZX_TMO_MS) == OS_R_EVT) ev = os_evt_get() & 0x3;
#endif
			now = sysTick64;
			/* 칩별 타임아웃: 마지막 처리 후 METER12_ZX_TMO_MS 동안 통보가 없으면 기존처럼 timeout 후 처리 */
			if (ev & 0x1) { meter_scan_proc(1); last1 = sysTick64; }
			else if (now - last1 >= METER12_ZX_TMO_MS) { meterZxTimeout(1); meter_scan_proc(1); last1 = sysTick64; }
#ifdef CH3
			if (ev & 0x2) { meter_scan_proc(2); last2 = sysTick64; }
			else if (now - last2 >= METER12_ZX_TMO_MS) { meterZxTimeout(2); meter_scan_proc(2); last2 = sysTick64; }
#else
			(void)last2;
#endif
		}
	}
}


int checkPassword(uint8_t *pwd) {
	return 1;
}

// 2025-3-25
void getMeterIpAddr(uint8_t *buf) {
	buf[0] = pInfo->ipAddr[0];
	buf[1] = pInfo->ipAddr[1];
	buf[2] = pInfo->ipAddr[2];
	buf[3] = pInfo->ipAddr[3];
}

// 2025-3-25
void setMeterIpAddr(uint32_t ipAddr) {
	pInfo->ipAddr[0] = ipAddr & 0xff;
	pInfo->ipAddr[1] = (ipAddr >> 8)  & 0xff;
	pInfo->ipAddr[2] = (ipAddr >> 16) & 0xff;
	pInfo->ipAddr[3] = (ipAddr >> 24) & 0xff;
}


// ftp client
#ifdef __FTP_CLIENT
void ftpc_notify (U8 event) {
  /* Result notification function. */

  switch (event) {
    case FTPC_EVT_SUCCESS:
      printf ("Command successful\n");
      break;

    case FTPC_EVT_TIMEOUT:
      printf ("Failed, timeout expired\n");
      break;

    case FTPC_EVT_LOGINFAIL:
      printf ("Failed, username/password invalid\n");
      break;

    case FTPC_EVT_NOACCESS:
      printf ("Failed, operation not allowed\n");
      break;

    case FTPC_EVT_NOTFOUND:
      printf ("Failed, file or path not found\n");
      break;

    case FTPC_EVT_NOPATH:
      printf ("Failed, working directory not found\n");
      break;

    case FTPC_EVT_ERRLOCAL:
      printf ("Failed, local file open error\n");
      break;

    case FTPC_EVT_ERROR:
      printf ("Failed, unspecified protocol error\n");
      break;
  }
}


void FTPC_Task(void) {
	U8 srvip[4] = {192,168,8,71};
	
	while (1) {
		if (daq.ftpreq) {
			daq.ftpreq = 0;				
			printf("--> start ftp client, %s\n", daq.filename);
			ftpc_connect (srvip, 0, FTPC_CMD_PUT, ftpc_notify);
		}
		else {
			osDelayTask(1000);
		}
	}
}


#endif
