#ifndef _METER_H

#define	_METER_H

/* [파형 보정 방침] 진단 스캐폴딩(WV_STAGED·WV_EN_*·WV_DIAG·WV_NO_M12_WFB·WV_WINDESPIKE)은 26/11/13 삭제.
   [결론] 워커 전원 무죄, THD는 전 구간 정상. M1/M2 WFB가 파형에 약간 커플링(THD 무관). */
#define	WV_NO_DESPIKE		/* [보정 OFF] despike 우회 유지(사용자 방침). despike 켜려면 이 줄 주석 처리 */
//#define	WV_QCAP		/* [보정 OFF] Quiet Capture off — raw 파형(사용자 방침). 켜려면 주석해제 */

//#include <LPC43xx.h>
#include "os_port.h"
#include "board.h"
#include "time.h"
#include <stddef.h>
#include <stdio.h>		/* FILE — fsSafeOpen 등(26/12/02) */

// Qual Test 
#undef	_QUAL_TEST

/* [FS 경로 분기] RL-FlashFS의 SPI NOR(SF0, S:)는 EFS라 서브디렉터리 미지원(플랫).
 *  NOSDMEM(=NOR/EFS, SV300_3CH 타겟)에선 폴더 대신 파일명 접두어 + 구분자 '_' 를 쓴다.
 *  NOSDMEM 미정의(MMC/FAT)에선 기존 서브폴더 경로 그대로 유지.
 *  접두어는 EFS 파일명 길이(31자) 여유 위해 짧게. */
#ifdef NOSDMEM   /* NOR EFS 플랫: 폴더→접두어, 구분자 '_' */
  #define	SYS_DIR           "sys"
  #define	LOG_PQ_DIR        "pq"
  #define	LOG_TREND_DIR     "trd"
  #define	LOG_EGY_DIR       "egy"
  #define	TRG_PQ_DIR        "tpq"
  #define	TRG_TRANSIENT_DIR "ttvc"
  #define	FW_DIR            "fw"
  #define	ALARM_DIR         "alm"
  #define	EVENT_DIR         "evt"
  #define	DIRSEP            "_"
#else            /* MMC FAT: 서브폴더 */
  #define	SYS_DIR           "\\system"
  #define	LOG_PQ_DIR        "\\log_pq"
  #define	LOG_TREND_DIR     "\\log_trend"
  #define	LOG_EGY_DIR       "\\log_egy"		/* HWV2: 일단위 에너지 아카이브 */
  #define	TRG_PQ_DIR        "\\trg_pq"
  #define	TRG_TRANSIENT_DIR "\\trg_tvc"
  #define	FW_DIR            "\\firmware"
  #define	ALARM_DIR         "\\alarm"
  #define	EVENT_DIR         "\\event"
  #define	DIRSEP            "\\"
#endif

/* [PQ 캡처 파일 접두어] 폴더/접두어 매크로 + 구분자 조합(NOR 플랫="tpq_", FAT="\trg_pq\").
 *  파형(LF)=W계열, RMS=D계열. FS_task 로테이션 분기·마스크에서 하드코딩 대신 사용한다.
 *  strncmp 길이는 sizeof-1로 산출하여 접두어 길이 변화(대문자→플랫)에 안전. */
#define	TRG_PQ_W_PREFIX		TRG_PQ_DIR DIRSEP "W"		/* W계열(파형 캡처) 그룹 접두어 */
#define	TRG_PQ_D_PREFIX		TRG_PQ_DIR DIRSEP "D"		/* D계열(RMS 캡처) 그룹 접두어 */
#define	TRG_PQ_W_MASK		TRG_PQ_DIR DIRSEP "W*.d"		/* W계열 ffind 마스크 */
#define	TRG_PQ_D_MASK		TRG_PQ_DIR DIRSEP "D*.d"		/* D계열 ffind 마스크 */

#define	ALOG_VER "0"
#define	ELOG_VER "0"
#define	QUAL_VER ""		/* 파일명 버전접두어 제거(ql1→ql, qw1→qw). 채널구분은 _mN 접미어로 통일(M0=_m0) */
#define	CONCAT(x, y) x""y
#define	CONCAT3(x, y, z) x""y""z
#define	CONCAT4(x, y, z, a) x""y""z""a
#define	CONCAT5(x, y, z, a, b) x""y""z""a""b

#ifdef NOSDMEM
  #define	TEMP_FILE	"_temp.$$$"		/* 앞 구분자 '_' 포함: CONCAT(XXX_DIR, TEMP_FILE)=<접두어>_temp.$$$ */
#else
  #define	TEMP_FILE	"\\temp.$$$"
#endif

#define	QW_TEMP_FILE	CONCAT5(LOG_PQ_DIR, DIRSEP, "qw", QUAL_VER, "_temp.d")
#define	QW_LAST_FILE	CONCAT5(LOG_PQ_DIR, DIRSEP, "qw", QUAL_VER, "_last.d")
#define	QL_TEMP_FILE	CONCAT5(LOG_PQ_DIR, DIRSEP, "ql", QUAL_VER, "_temp.d")

#define	QW_FILE CONCAT5(LOG_PQ_DIR, DIRSEP, "qw", QUAL_VER, "_")
#define	QL_FILE CONCAT5(LOG_PQ_DIR, DIRSEP, "ql", QUAL_VER, "_")

#define	SETTING_FILE	CONCAT3(SYS_DIR, DIRSEP, "settings.d")
#define DEMAND_FILE CONCAT3(SYS_DIR, DIRSEP, "demand.d")
#define DEMAND_FILE1 CONCAT3(SYS_DIR, DIRSEP, "demand.d1")
#define DEMAND_FILE2 CONCAT3(SYS_DIR, DIRSEP, "demand.d2")
#define	ENERGY_FILE	CONCAT3(SYS_DIR, DIRSEP, "energy.d")

#define	ENERGY_LOG_FILE0	CONCAT3(SYS_DIR, DIRSEP, "egy_log0.d")
#define	ENERGY_LOG_FILE1	CONCAT3(SYS_DIR, DIRSEP, "egy_log1.d")
#define	EGY_ARCH_FILE		CONCAT3(LOG_EGY_DIR, DIRSEP, "egy")	/* HWV2: egy<YYYYMM>_m{id}.d 월단위 append (egy_log*와 접두어 통일) */

#define	MAXMIN_FILE	CONCAT3(SYS_DIR, DIRSEP, "maxmin.d")
#define	ALARM_ST_FILE CONCAT3(SYS_DIR, DIRSEP, "astat.d")
#define	ALARM_ST_FILE1 CONCAT3(SYS_DIR, DIRSEP, "astat.d1")
#define	ALARM_ST_FILE2 CONCAT3(SYS_DIR, DIRSEP, "astat.d2")
#define	ALARM_DEF_FILE CONCAT3(SYS_DIR, DIRSEP, "almdef.d")	/* 알람설정(almSet) 영속 파일(3채널) */
#define	REMOTE_LOG_FILE CONCAT3(SYS_DIR, DIRSEP, "rlogin.d")	/* 원격 링크 로그인 성공 기록(web.c, 16B 레코드) */
#define	LOGO_FILE CONCAT3(SYS_DIR, DIRSEP, "logo.d")		/* [26/11/19] 웹 사이드바 로고: 8B 헤더('LOGO',ver) + PNG/JPG/GIF/WEBP ≤64KB */
#define	LOGO_MAX	(64u * 1024u)
#define	REMOTE_LOG_REC	16
#define	REMOTE_LOG_KEEP	20
#define	PQE_DEF_FILE CONCAT3(SYS_DIR, DIRSEP, "pqedef.d")	/* PQE/Transient/Waveform/Trend 설정 영속(3채널, SETTINGS 미포함분) */
int storePqeDef(void);
int loadPqeDef(void);
#define ALARM_LIST_FILE CONCAT5(ALARM_DIR, DIRSEP, "alog", ALOG_VER, "_")
#define EVENT_LIST_FILE CONCAT5(EVENT_DIR, DIRSEP, "elog", ELOG_VER, "_")
#define TREND_FILE CONCAT3(LOG_TREND_DIR, DIRSEP, "trd")

#define	EVENT_FIFO_FILE	CONCAT5(EVENT_DIR, DIRSEP, "elog", ALOG_VER, "_fifo.d")
#define	ALARM_FIFO_FILE	CONCAT5(ALARM_DIR, DIRSEP, "alog", ALOG_VER, "_fifo.d")
/* 손상 FIFO 1회 정리: 이 파일이 없을 때만 ALARM_FIFO_FILE 삭제 후 생성(재실행 방지). 다시 purge하려면 센티넬 삭제 */
#define	ALARM_FIFO_PURGE_SENTINEL	CONCAT3(ALARM_DIR, DIRSEP, "alog0_fifo_purged_once.d")

// Alarm/Event 보존 건수 제한
#define	ALARM_LOG_CAP	1024
#define	EVENT_LOG_CAP	1024

#define	LOG_FIFO_SIZE	ALARM_LOG_CAP

#define	F_INIT	"init.ini"

// SPI Flash 로그 예산(바이트). HWV2=MX25L12835F 16MB, 기본=MX25L1636E 2MB
#ifdef HWV2
/* 16MB: PQ/Trend/에너지 모두 약 35일 보존
 *  PQ    ~11.1MB(10분×3CH×35일), Trend ~2.77MB(15분×4그룹×35일), 에너지 아카이브 ~42KB */
#define	FLASH_LOG_BUDGET_PQ		(11500UL * 1024UL)
#define	FLASH_LOG_BUDGET_TREND	(3000UL * 1024UL)
#define	FLASH_LOG_BUDGET_EGY	(1024UL * 1024UL)	/* egy<YYYYMM>_m{id}.d 월단위 24개월+여유 */
#else
#if (METER_CH_COUNT > 1)
#define	FLASH_LOG_BUDGET_PQ		(1400UL * 1024UL)	/* 3CH: ql/qw × M0~M2 */
#else
#define	FLASH_LOG_BUDGET_PQ		(800UL * 1024UL)
#endif
#define	FLASH_LOG_BUDGET_TREND	(320UL * 1024UL)
#endif

/* 로그 로테이션 보존정책 — 새 로그 생성 시 오래된 것 1개 정리(용량 예산 트림과 병행). */
#define	CAP_KEEP_EVENTS		100	/* PQ 캡처: WSAG/WSWL/WOC 계열·DSAG/DSWL/DOC 계열 각각 최근 100 이벤트 */
#define	QUAL_KEEP_DAYS		60	/* ql/qw(주간): 최근 60일 — 26/12/14 90→60(살아 있는 파일 축소 → 조각 모음 후 여유 확보) */
#define	EGY_KEEP_MONTHS		6	/* 에너지 아카이브(월간): 최근 6개월. 15분 슬롯(96)로 레코드 1552B/일(약 4배↑) → 6개월 유지로 예산 1MB 내 */
uint32_t logCutoffKeyDays(int days);	/* meter.c: days일 전 날짜키(YYYYMMDD), RTC 미설정 시 0 */
uint32_t logCutoffKeyMonths(int months);	/* meter.c: months개월 전 월키(YYYYMM), RTC 미설정 시 0 */

// trdTime[] 인덱스 4 => 10분
#define	TREND_DEFAULT_INTERVAL_INDEX	4

#if defined(CH3) || defined(CH1)
#define METER_CH_COUNT 3
#define ENERGY_CH_COUNT 3
#else
#define METER_CH_COUNT 2
#define ENERGY_CH_COUNT 2
#endif

#define MAX_CH		9

/* 활성 미터 채널(스캔·Wave·Meter 태스크): 빌드 매크로만 사용, getHwCh() 무관
 *  CH1  → 1채널(M0)
 *  CH3  → 3채널(M0~M2)
 *  둘 다 없음 → 2채널(M0,M1) */
#ifdef CH1
#define ACTIVE_METER_CH_COUNT 1
#else
#define ACTIVE_METER_CH_COUNT METER_CH_COUNT
#endif

/* Energy 배열 차원 — cell[GROUP][MODE][SIGN] (Modbus: Total 6워드 구맵 유지 후 PhA~C)
 *  GROUP: Total(3상 합) / PhA / PhB / PhC
 *  MODE : kWh / kvarh / kVAh
 *  SIGN : Import / Export */
typedef enum {
	EGY_MODE_KWH   = 0,
	EGY_MODE_KVARH = 1,
	EGY_MODE_KVAH  = 2,
	EGY_MODE_COUNT = 3
} ENERGY_MODE;

typedef enum {
	EGY_SIGN_IMPORT = 0,
	EGY_SIGN_EXPORT = 1,
	EGY_SIGN_COUNT  = 2
} ENERGY_SIGN;

typedef enum {
	EGY_GRP_TOTAL = 0,
	EGY_GRP_PH_A  = 1,
	EGY_GRP_PH_B  = 2,
	EGY_GRP_PH_C  = 3,
	EGY_GRP_COUNT = 4
} ENERGY_GROUP;

typedef enum {
	EGY_PERIOD_TOTAL     = 0,	/* 누적 */
	EGY_PERIOD_THIS_MONTH = 1,
	EGY_PERIOD_LAST_MONTH = 2,
	EGY_PERIOD_COUNT     = 3
} ENERGY_PERIOD;

#define ENERGY_MODE_COUNT   EGY_MODE_COUNT
#define ENERGY_SIGN_COUNT   EGY_SIGN_COUNT
#define ENERGY_GROUP_COUNT  EGY_GRP_COUNT
#define ENERGY_PERIOD_COUNT EGY_PERIOD_COUNT
#define ENERGY_REG64_VALS   (ENERGY_MODE_COUNT * ENERGY_SIGN_COUNT * ENERGY_GROUP_COUNT)

/* Demand 배열 차원 의미 매크로 */
#define DEMAND_PHASE_COUNT   3   /* I, DD_I, etc. */
#define DEMAND_PQ_DIR_COUNT  2   /* P/Q 방향 (예: imp/exp 또는 lag/lead) */

/* Modbus 채널 베이스 — METER_DEF 오프셋 매크로는 METER_DEF 정의 뒤 참고 */
#define	ADD_ADE9000_M2 10000
#define	ADD_ADE9000_M3 20000

#define ZCT_NONE		0
#define ZCT_2000_1		1
#define ZCT_2500_1		2
#define ZCT_300_1		3

#define	MAC_MSB0	0x1e
#define	MAC_MSB1	0x35


typedef struct {
	uint16_t mk;
	uint16_t crc;
	uint16_t reserved[2];
	int64_t	kWh[8];		// kWh=imp/exp/tot/net, this month imp/exp/tot/net
	int64_t	kvarh[8];	// kvarh=imp/exp/tot/net, this month imp/exp/tot/net
	int64_t	kVAh[2];	// tot, this month
} FRAM_ENERGY1;

typedef struct {
	uint16_t mk;
	uint16_t crc;
	uint16_t amr[2];
	int64_t kWh[4];		
	int64_t kvarh[4];	
	int64_t kVAh;			
} FRAM_ENERGY2;


typedef struct {
	uint16_t year;
	uint16_t month;
	uint16_t mday;
	uint16_t hour;
	uint16_t minute;
	uint16_t sec;
} TIME_STAMP;


// WaveFormBuffer : 2048, 32bit memory(16 Page), 각 상별로 256 데이터 저장한다 
// 1. 8k Sample : 32m Interrupt 발생된다.
// 2. 32k Sample : 8ms 마다 interrupt 발생된다.
// 데이터 수집을 위해 page 7, 15가 찰때 마다 intr이 발생되므로 주기는 16ms/4ms 이다 

//  8k sps : 1 PG_BUF = 16 sample -> 8000/16 = 1초에 500 page 필요하다 
#define	PG8K_CNT_1s		(500)		

// 32k sps : 1 PG_BUF = 16 sample -> 32000/16 = 1초에 2000 page 필요하다
// XXX: 1초 데이터 저장, 1000ms/8ms=125*16page=2000 page 필요하다 
#define	PG32K_CNT_1s	(2000)	

// 200ms 마다 sample 수집해서 보낸다, Dobule buffer로 사용한다 
#define	PG8K_CNT	(PG8K_CNT_1s/5)			//  500/5 -> 100
#define	PG32K_CNT	(PG32K_CNT_1s/5)		// 2000/5 -> 400

//#define	PG_BUF_CNT	(PG32K_CNT*2)
#define	PG_BUF_CNT	(PG8K_CNT*2)

#define	L_HFWVWIN	6400	// 32k sps, 200ms 저장
#define	L_LFWVWIN	1600	//  8k sps, 200ms 저장
#define	N_WAVE_WIN	6		/* WAVE_WINDOW 링 깊이(30cycle pre/post 확보, 200ms×6=1200ms) */

typedef struct {
	int32_t w[3][L_HFWVWIN];
} WAVE_PHASE_HF;

typedef struct {
	int32_t w[3][L_LFWVWIN];
} WAVE_PHASE_LF;


//typedef struct {
//	uint64_t ts;
//	float vrms[3], irms[3];
//	int32_t hI[3][L_HFWVWIN];
//	int32_t hU[3][L_HFWVWIN];	
//	int32_t lI[3][L_LFWVWIN];	// 12cyc sample
//	int32_t lU[3][L_LFWVWIN];	
//} WAVE_WINDOW;
typedef struct {
	uint64_t ts;
	float vrms[3], irms[3];
	WAVE_PHASE_HF hI;
	WAVE_PHASE_HF hU;	
	WAVE_PHASE_LF lI;	// 12cyc sample
	WAVE_PHASE_LF lU;	
} WAVE_WINDOW;

typedef struct {
	int ix;
	WAVE_WINDOW	ww[N_WAVE_WIN];
} WAVE_WINDOW_BLK;

//typedef struct {
//	int32_t hD[3][L_HFWVWIN];
//} WAVE_32K_DATA;

typedef struct {
	uint16_t	fr, re;
	uint64_t ts;
	//int32_t I[3][1280];
	//int32_t U[3][1280];
//	int32_t I[3][1024];
//	int32_t U[3][1024];		
	int32_t I[3][L_HFWVWIN];	// 12cyc sample
	int32_t U[3][L_HFWVWIN];	
} WAVE_32K_BUF;


typedef struct {
	uint16_t	fr, re;
	uint64_t ts;
	float	vrms[3], irms[3];
	//int32_t I[3][1280];
	//int32_t U[3][1280];
//	int32_t I[3][1024];
//	int32_t U[3][1024];	
	int32_t I[3][L_LFWVWIN];	// 12cyc sample
	int32_t U[3][L_LFWVWIN];	
	int32_t Upp[3][L_LFWVWIN];
} WAVE_8K_BUF;

// wave capture buffer
#define	N_DAQ_BUF	(32000)
typedef struct {
	uint16_t	dx, complete, ftpreq;
	uint64_t	ts;
	
	char	filename[32];
	uint8_t	*ftpbuf;
	int		_filesize, _nleft, _fileptr;
	int		idle;
	//
	int 	normalize;
	// header (onion type)
	float vfull, ifull;
	float vscale, iscale;
	//
	uint32_t chunkId, chunkSize;
	uint32_t format;
	uint32_t subChunk1Id, subChunk1Size;
	uint16_t audioFormat, nChannels;
	uint32_t sampleRate, byteRate;
	uint16_t blockAlign, bitsPerSample;
	uint32_t subChunk2Id, subChunk2Size;
	union {
		int 	   ldata[N_DAQ_BUF][6];	// variable rate buffer;
		short		 sdata[N_DAQ_BUF*2][6];	// variable rate buffer;
	} wd;
} DAQ_BUF;

// Transient Capture용
//#define	N_HFCAP	1600
#define	N_HFCAP	(1600*2)

//typedef struct {	
//	uint64_t ts;	// 발생시각
//	float	scale;
//	uint16_t pos, mask, srate, _r;
//	int32_t hU[3][N_HFCAP];		
//	int32_t hI[3][N_HFCAP];
//} WAVE_HF_CAP;

// 전압 또는 전류만 저장한다 
typedef struct {	
	uint64_t ts;	// 발생시각
	float	scale;
	uint16_t pos, mask, srate, _r;
	int32_t hD[3][N_HFCAP];		
} WAVE_HF_CAP;

//// Sag/Swell Capture용
#define	N_LFCAP	(1600*3)	/* 4800 = 30cycle@50Hz(600ms@8kHz) 최대 캡처 버퍼 */
#define	DEF_PRE_CYC	10		/* 기본 pre-trigger(cycle) — 레지스터 미설정 시 (26/12/03 6→10) */
#define	DEF_POST_CYC	20		/* 기본 post-trigger(cycle) (26/12/03 18→20, 합 30 = N_LFCAP) */

typedef struct {
	uint64_t ts;		// 발생시각
	float		scale;	// 전압 scale (vscale)
	uint16_t pos;		// 캡처 내 트리거 위치(=pre 샘플수)
	uint16_t mask;	// 발생이벤트 위치, mask

	uint16_t srate;
	uint16_t ver;		// 포맷버전: 2 = V+I + 가변길이(count)

	float		iscale;	// 전류 scale
	uint16_t count;		// 상별 유효 샘플수(pre+post, 가변) — dense 저장
	uint16_t _pad;
	int32_t lW[3][N_LFCAP];	// 전압(dense: [3][count] 유효, 이후는 미사용)
	int32_t lI[3][N_LFCAP];	// 전류
} WAVE_LF_CAP;

#define	N_FASTRMS_BUF	60

typedef struct {
	uint64_t ts;
	int32_t U[3][120];
	int32_t I[3][120];
} FAST_RMS;

typedef struct {
	int fr, re, ix, n;
	FAST_RMS	buf[N_FASTRMS_BUF];
} FAST_RMS_BUF;


typedef struct {
	uint64_t ts;
	uint16_t pos, mask, ver, _r0;	// ver(기존 _r0[0]): 1 = 전압+전류 동시저장
	float	rms[3][1200];	// 전압 RMS(항상)
	float	I[3][1200];		// 전류 RMS(신규, 항상)
} RMS_CAP;


typedef struct {
	uint64_t ts;	// 발생시각
	
	uint16_t pos[2];
	uint16_t mask;	// 발생이벤트 위치, mask
	uint16_t type;	// 0: start, 1: end
	
	uint16_t sampleRate;	// 8000 or 32000
	uint16_t _r;
	
	float		val[3];	// sag/swell Value
	float		engMax;	// U full
	int32_t rawMax;	// adc Full
	
	int32_t lU[3][N_LFCAP];
	int32_t lI[3][N_LFCAP];	
	float	U[3][1200];
	float	I[3][1200];
} PQ_EVT_CAP;



#define	M_FFT	4096
#define	N_FFT	1600

typedef struct {
	float cos_rdx[M_FFT/2], sin_rdx[M_FFT/2];	// radix2:N/2, bluestein:N
	float cos_czt[N_FFT], sin_czt[N_FFT];			// radix2:N/2, bluestein:N
	float xreal[N_FFT], ximag[N_FFT];					// input
	float areal[M_FFT], aimag[M_FFT];	
	float breal[M_FFT], bimag[M_FFT];	
	float creal[M_FFT], cimag[M_FFT];	
	float amp[N_FFT/2];												// output
} FFT_CZT;


//typedef union {
//	int16_t b16[2];
//	int32_t b32;
//} UBUF;

//// single page (128 Sample, 128/8=16/Phase
//typedef struct {
//	int32_t	ub[128];	// 8 channel * 16 data
//} WAVE8k_PAGE;

// 32K Wave, SINC Filter Range: 67,107,786/V
// 8K  Wave, Decimation Filter Range : 74,518,688

// 한페이지에 128 sample, phase당 16 sample
// 1초 sample 저장위해 512 page 필요하다 

//typedef struct {
//	int fr, re;
//	int32_t wb[PG8K_CNT][128];
//} WAVE8k_PGBUF;

typedef struct  {
	int32_t buf[128];
} WVPG;

//typedef struct {
//	int fr, re;
//	//WVPG wb[PG32K_CNT];
//	uint32_t ts[PG32K_CNT];
//	int32_t wb[PG32K_CNT][128];
//} WAVE32k_PGBUF;

// 2019-9-18: time stamp 추가
// 2023-5-10: ready 추가
typedef struct {
	int fr, re, count;
	uint16_t lastolc, olc;
	uint64_t ts;
	int hs, halfFull;	// high speed, buff full
	
	WVPG	wb[PG_BUF_CNT];
	//int32_t wb[PG32K_CNT][128];
} WAVE_PGBUF;

typedef struct {
	int16_t fr, re;
	int16_t	wave[1024][6];
} ADE_WAVE;

//typedef struct {
//	int32_t	wv[N_WAVE*8][7];
//} WV32_BUF;

enum BAUDRATE {
	B9600,
	B19200,
	B38400,
	B57600,
	B115200
};

enum CT_TYPE {
	CT_5A,
	CT_100mA,
	CT_333mV,
	CT_RCT,
};

enum FREQ_VAL {
	FREQ_60,
	FREQ_50
};

// 2016-12-19, Wiring mode 추가
enum WIRING_MODE {
	NOT_USED,
	WM_3LN3CT, //WM_3P4W,
	WM_3LL2CT, //WM_3P3W(2CT)
	WM_3LL3CT, //WM_3P3W(3CT),
	WM_1LN1CT_L1, //WM_1P2W,
	WM_1LN1CT_L2, //WM_1P2W,
	WM_1LN1CT_L3, //WM_1P2W,
	WM_1LL2CT, //WM_1P3W
	SIMULATION,
};
#define IS_WM_1LN1CT(w) ((w) >= WM_1LN1CT_L1 && (w) <= WM_1LN1CT_L3)

typedef struct {
	uint32_t utc;	  // Year-Month-MDay, hour:minute:second	
	uint16_t vType, meterStatus;
	float Freq;
	float	Temp;
	//
	float U[4];	
	float	Upp[4];		// U[3] = average
	float Ubal[2];	// Uu/Uo
	float	Uzs[2], Ups[2], Uns[2];	// zero seq., pos. seq., negative seq.
	float Uangle[3];
	float UUndev[3];
	float UOvdev[3];	
	//
	float	I[4], Itot, In, Isum, Ig; // In: Neutal Current(measured), Isum: Neutral Current(Calculated)
	float 	Izs[2], Ips[2], Ins[2];
	float Iangle[3];
	float	Ibal[2];
	//
	float	P[4], fP[4];	
	float	Q[4], fQ[4];
	float	S[4], fS[4];
	float	PF[4], dPF[4];
	float 	D[4];	// deformed power D
	float 	Pangle[4];	// power angle.
	//
	float 	THD_U[3], THD_Upp[3];
	float	CF_U[3], CF_Upp[3];
	float 	THD_I[3], TDD_I[3], KF_I[3], CF_I[3];
	float fU[4], fI[4];	// float _r2[27];
} METERING;

typedef struct {
	uint32_t mdTime;
	float	value;	
} MAX_DEMAND;

typedef struct {
	// Max Demand
	MAX_DEMAND MD_P[2], MD_Q[2], MD_S, MD_I[3];
	// Dynamic Demand
	uint32_t ddTime;
	float DD_P[2], DD_Q[2], DD_S, DD_I[3];
	// present Demand
	float	CD_P[2], CD_Q[2], CD_S;
	// Predict Demand
	float	PD_P, DD_P_15, _r[2];	
	// Demand Log(24시간=4*24)	
	uint32_t dmdLogTs;	// demand log의 시작 시간, 0=미지정
	float	DP_P_Log[96];
	float r1[18];
	uint16_t magic, crc;
} DEMAND;
//


#define	MAX_EREG64	(99999999999LL)
#define	EREG32_UNIT		(100)

// REG64: 99,999,999.999 Wh (1Wh 단위) — 누적 전용, 24셀 = 4 group × 3 mode × 2 sign
typedef struct {
	uint64_t cell[ENERGY_GROUP_COUNT][ENERGY_MODE_COUNT][ENERGY_SIGN_COUNT];
} ENERGY_REG64;

// REG32: 99,999,999.9 kWh (0.1kWh 단위) — Modbus 표시·현월/전월
typedef struct {
	uint32_t cell[ENERGY_GROUP_COUNT][ENERGY_MODE_COUNT][ENERGY_SIGN_COUNT];
} ENERGY_REG32;

typedef struct {
	float cell[ENERGY_GROUP_COUNT][ENERGY_MODE_COUNT][ENERGY_SIGN_COUNT];
} ENERGY_FREG;

typedef struct {
	uint32_t cell[ENERGY_GROUP_COUNT][ENERGY_MODE_COUNT][ENERGY_SIGN_COUNT];
} ENERGY_MONTH_WH;

#define EGY_VAL(reg, mode, sign, grp) \
	((reg).cell[(grp)][(mode)][(sign)])
#define EGY_TOTAL(reg, mode, sign) \
	EGY_VAL(reg, mode, sign, EGY_GRP_TOTAL)
#define EGY_PHASE(reg, mode, sign, ph) \
	EGY_VAL(reg, mode, sign, (EGY_GRP_PH_A + (ph)))

// Ereg32[period]: 누적/현월/전월(Modbus U32), Ereg64: 고해상도 누적만(Modbus U64)
typedef struct {
	ENERGY_REG32	Ereg32[ENERGY_PERIOD_COUNT];
	ENERGY_REG64	Ereg64;
} ENERGY;

/* ENERGY_NVRAM 포맷 식별 — Ereg64 누적만, 현월/전월은 month_wh·Ereg32_last */
#define	ENERGY_NVRAM_MAGIC	0x1234abd0

typedef struct {
	uint32_t magic;
	uint32_t ts;
	ENERGY_REG64 Ereg64[ENERGY_CH_COUNT];
	ENERGY_MONTH_WH month_wh[ENERGY_CH_COUNT];
	ENERGY_REG32 Ereg32_last[ENERGY_CH_COUNT];
	uint16_t seqLo, seqHi;	/* [26/11/16] FRAM 교대 저장 순번(구 _r[0..1], 크기 불변) */
	uint16_t _r, crc;
} ENERGY_NVRAM;


typedef struct {
	// deviation
	float Uud[3], Uuv[3], Uod[3], Uov[3];
	// Flicker
	float Pi[3], Pst[3], Plt[3];		
	float	SV[3], SVM[3];	
	float r[23];	
} VQDATA;

#ifdef VQ_VAR_V0

// EN50160
typedef struct {
	uint32_t sTime, eTime;
	uint16_t status, compliance;
	uint16_t Fvar1, Fvar2, Ubalance;
	uint16_t Uvar1[3], Uvar2[3];
	uint16_t Pst[3], Plt[3];
	uint16_t Dip[3], Swell[3];
	uint16_t INTRs[3], INTRl[3];	// Short Interruption, Long Interruption
	uint16_t Urc[3];	//rapid change
	uint16_t THD[3], Harmonice[3], SV[3];
	uint16_t r1[5];
} EN50160;

#else

// EN50160
typedef struct {
	uint32_t sTime, eTime;
	uint32_t compliance;
	// variation
	uint16_t Fvar1, Fvar2;
	uint16_t Volt1[3], Volt2[3];
	uint16_t Voltbal;
	uint16_t VoltThd[3], VoltHd[3];
	uint16_t Pst[3], Plt[3], Svolt[3];
	// event count
	uint16_t sag[4], swell[4];
	uint16_t shortIntr[4], longIntr[4];	// Short Interruption, Long Interruption
	uint16_t rvc[4];
} EN50160;

#endif

typedef struct {
	uint16_t U[3][64];
	uint16_t Upp[3][64];
	uint16_t I[3][64];	
	uint16_t r1[24];
} HARMONICS;

typedef struct {
	float U[3][64];
	float Upp[3][64];
	float I[3][64];	
	float r1[24];
} HARMONICS_RAW;

typedef struct {
	uint16_t U[3][64];
	uint16_t Upp[3][64];
	uint16_t I[3][64];
	uint16_t r[24];
} INTERHARMONICS;

// modbus
typedef struct {
	int16_t U[3][160];	
	int16_t Upp[3][160];	
	int16_t I[3][160];	
	float	vscale;
	float iscale;
	int16_t r[6];
} WAVEFORM_L16;

typedef struct {
	int16_t ph[640];	
	//float ph[640];
} WAVEPHASE;

typedef struct {
	WAVEPHASE U[3];	
	WAVEPHASE Upp[3];	
	WAVEPHASE I[3];	
	int Umax[3], UppMax[3], Imax[3];
	float vscl[3], iscl[3];
} WAVEFORM_GUI;


typedef struct {
	float max;
	uint32_t max_ts;
	float min;
	uint32_t min_ts;
} MAXMIN_DATA;

typedef struct {
	uint16_t chan, cond;
	float level;	
	uint16_t status, count;	
} ALARM_DATA;

typedef struct {
	uint16_t fr, re;
	uint32_t resetTs;	
	ALARM_DATA st[32];
	uint32_t updateTs;	
	uint16_t almCount, _r;	
} ALARM_STATUS;

#define	N_ALARM_LIST	32
#define	N_ALARM_FIFO	ALARM_LOG_CAP

typedef struct {
	uint32_t ts;
	uint16_t status;	// 0 : Normal, 1: Alarm
	uint8_t chan, cond;
	float	level;
	float	value;			// min or max;
} ALARM_LOG;

typedef struct {
	int	magic;
	int 	fr;
	int 	count;
	uint32_t ts;
} ALARM_HEAD;

typedef union {
	ALARM_HEAD	head;
	ALARM_LOG	data;
} ALARM_U;

typedef struct {
	uint16_t 	fr, re, count, seq;
	ALARM_LOG	alog[N_ALARM_LIST];
	uint16_t 	_r1[40];
} ALARM_LIST;

#if 1	/ 2025-3-13
typedef struct {
	uint16_t 	fr, re, count, next;
	ALARM_LOG	alog[N_ALARM_FIFO];
} ALARM_FIFO;
#endif

#define	E_SAG	1		
#define	E_SWELL	2
#define	E_sINTR	3
#define	E_lINTR	4
#define	E_OC	5
#define	E_RVC	6
#define	E_TrV	7
#define	E_TrC	8
// IOM
#define	E_SOE	9

#define	N_EVENT_LIST	32
#define	N_ITIC_LIST		32
// EVENT Log : 14 wrod
#define	N_EVENT_FIFO	EVENT_LOG_CAP

typedef struct {
	uint32_t startTs;
	uint16_t msec, duration, type, mask;
	float	level[3];
} EVENT_LOG;

typedef struct {
	uint16_t 	fr, re, count, seq;
	EVENT_LOG 	elog[N_EVENT_LIST];
	uint16_t 	_r1[2];
} EVENT_LIST;

typedef struct {
	uint32_t startTs;
	uint16_t msec, duration, type, mask;
	float	level[3];
	float	norm;	// 정격전압, 정격전류
} ITIC_LOG;

typedef struct {
	uint16_t 	fr, re, count, seq;
	ITIC_LOG 	elog[N_ITIC_LIST];
	uint16_t 	_r1[8];
} ITIC_EVT_LIST;

typedef ALARM_HEAD EVENT_HEAD;

typedef union {
	EVENT_HEAD	head;
	ITIC_LOG		data;
} EVENT_U;


typedef struct {
	uint16_t fr, re, count, next;
	ITIC_LOG elog[N_EVENT_FIFO];
//	uint16_t ipsm_count, r[3];
} EVENT_FIFO;


#define	N_EVENT_Q	1024
// 10분간 발생 이벤트 임시 저장
typedef struct {
	uint16_t count;
	EVENT_LOG eq[N_EVENT_Q];
} EVENT_Q;

typedef struct {
	uint16_t tvc, tcc;
	uint16_t oc, sag, swell, intr;
	uint16_t _r[4];
} PQ_EVENT_COUNT;

typedef struct {
	uint16_t fr, re;
	uint32_t rstTime;
	MAXMIN_DATA	Freq;
	MAXMIN_DATA	Temp;
	MAXMIN_DATA	U[4];
	MAXMIN_DATA Upp[4];
	MAXMIN_DATA I[4], Itot, In, Isum;
	MAXMIN_DATA P[4], Q[4], S[4];
	MAXMIN_DATA PF[4];
	MAXMIN_DATA THD_U[3], THD_Upp[3], THD_I[3];
	uint32_t ts;	// update
	uint16_t r0, crc;
	uint16_t r1[6];
} MAXMIN;

/* 통신 설정 블록 — Modbus 7110~7519 (410워드). 순서: Ethernet → Modbus → MQTT → SNMP → SNTP → 예약(100).
 * 2026-10-28 신규 레이아웃: DAQ 삭제, Modbus TCP Enable·MQTT 추가, SNMP 문자열(구 snmp.d)·SNTP 서버명·
 * Timezone(구 ETC 7401) 편입. 문자열은 1워드=2글자(바이트 순서는 host 와 같음), NUL 종단(최대 길이-1 글자).
 * 비밀번호도 Modbus로 읽고 쓸 수 있다(사용자 결정 2026-10-28). */
#define COMM_STR_S	32		/* 짧은 문자열 바이트(16워드) */
#define COMM_STR_L	64		/* 긴 문자열 바이트(32워드) — MQTT 브로커·토픽 */
typedef struct {
	/* ── Ethernet 7110~7149 ── */
	uint16_t dhcpEn;					/* 7110 DHCP (0:OFF, 1:ON) */
	uint16_t ip0[4], sm0[4], gw0[4], dns0[4];	/* 7111~7126 IP·Subnet·Gateway·DNS */
	char     host[COMM_STR_S];			/* 7127~7142 호스트명 */
	uint16_t _rEth[7];					/* 7143~7149 예약 */
	/* ── Modbus 7150~7159 ── */
	uint16_t mbTcpEn;					/* 7150 Modbus TCP 서버 (0:OFF, 1:ON, 기본 1) — 부팅 시 반영 */
	uint16_t tcpPort;					/* 7151 Modbus TCP 포트 (기본 502) */
	uint16_t devId;						/* 7152 Unit ID (1~247) */
	uint16_t _rMb[6];					/* 7153~7158 예약 */
	uint16_t layoutVer;					/* 7159 settings.dat 레이아웃 버전(내부값) */
	/* ── MQTT 7160~7289 ── */
	uint16_t mqttEn;					/* 7160 MQTT (0:OFF, 1:ON) — 부팅 시 반영 */
	uint16_t mqttPort;					/* 7161 브로커 포트 (기본 1883) */
	uint16_t mqttInterval;				/* 7162 전송 주기(초) 10~300, 기본 30 */
	uint16_t mqttQos;					/* 7163 QoS 0/1 */
	uint16_t mqttRetain;				/* 7164 Retain 0/1 */
	uint16_t mqttKeepAlive;				/* 7165 Keep-alive(초), 기본 60 */
	uint16_t mqttTls;					/* 7166 TLS 0/1 (1차 미지원 — 0) */
	uint16_t mqttFormat;				/* 7167 페이로드 형식 (0:JSON) */
	char     mqttHost[COMM_STR_L];		/* 7168~7199 브로커 IP 또는 도메인 */
	char     mqttClientId[COMM_STR_S];	/* 7200~7215 빈 값이면 sv300-<SN> */
	char     mqttUser[COMM_STR_S];		/* 7216~7231 */
	char     mqttPass[COMM_STR_S];		/* 7232~7247 */
	char     mqttTopic[COMM_STR_L];		/* 7248~7279 빈 값이면 sv300/<SN>/data */
	uint16_t _rMqtt[10];				/* 7280~7289 예약 */
	/* ── SNMP 7290~7399 ── */
	uint16_t snmpEn;					/* 7290 SNMP 에이전트 (0:OFF, 1:ON) — 부팅 시 반영 */
	uint16_t snmpVer;					/* 7291 허용 버전 (0:v1/v2c, 1:v1/v2c/v3, 2:v3 only) — 부팅 시 반영 */
	uint16_t trapEn;					/* 7292 Trap (0:OFF, 1:ON) — 저장 즉시 반영 */
	uint16_t trap_ip[4];				/* 7293~7296 Trap 수신지(NMS) IP */
	uint16_t snmpV3AuthProto;			/* 7297 v3 인증 (0:SHA-1 기본, 1:SHA-256) — 부팅 시 반영. 옛 예약(0)=SHA-1 */
	uint16_t _rSnmp0[2];				/* 7298~7299 예약 */
	char     snmpCommunity[COMM_STR_S];	/* 7300~7315 읽기 커뮤니티(Trap 공용), 빈 값이면 public */
	char     snmpContact[COMM_STR_S];	/* 7316~7331 sysContact */
	char     snmpLocation[COMM_STR_S];	/* 7332~7347 sysLocation */
	char     snmpV3User[COMM_STR_S];	/* 7348~7363 v3 USM 사용자 */
	char     snmpV3AuthPass[COMM_STR_S];/* 7364~7379 v3 인증 비밀번호(SHA-1/SHA-256, 8자 이상) */
	char     snmpV3PrivPass[COMM_STR_S];/* 7380~7395 v3 암호화 비밀번호(AES-128, 선택) */
	uint16_t _rSnmp1[4];				/* 7396~7399 예약 */
	/* ── SNTP 7400~7419 ── */
	uint16_t useSntp;					/* 7400 SNTP (0:OFF, 1:ON) */
	uint16_t sntpInterval;				/* 7401 동기 주기(분) */
	int16_t  timezone;					/* 7402 Timezone(분, 서울 540) */
	char     sntpServer[COMM_STR_S];	/* 7403~7418 NTP 서버 IP 또는 도메인 */
	uint16_t _rSntp;					/* 7419 예약 */
	/* ── 원격 접속 7420 ── */
	uint16_t remoteEn;					/* 7420 원격 대시보드 서명링크 (0:OFF 기본, 1:ON) — 저장 즉시 반영. OFF면 /auth/remoteNonce·/dashboard/ 404 */
	/* ── 예약 7421~7519 ── */
	uint16_t _rsv[99];
} COMM_CFG;

/* COMM_CFG = Modbus 7110~7519(410워드) 고정 — 크기·묶음 시작이 바뀌면 뒤 레지스터·settings.dat가 밀리므로 컴파일 에러 */
typedef char comm_cfg_layout_check[(sizeof(COMM_CFG) == 410 * 2) ? 1 : -1];
typedef char comm_cfg_mb_check  [(offsetof(COMM_CFG, mbTcpEn) ==  40 * 2) ? 1 : -1];
typedef char comm_cfg_mqtt_check[(offsetof(COMM_CFG, mqttEn)  ==  50 * 2) ? 1 : -1];
typedef char comm_cfg_snmp_check[(offsetof(COMM_CFG, snmpEn)  == 180 * 2) ? 1 : -1];
typedef char comm_cfg_sntp_check[(offsetof(COMM_CFG, useSntp) == 290 * 2) ? 1 : -1];
typedef char comm_cfg_rmt_check [(offsetof(COMM_CFG, remoteEn) == 310 * 2) ? 1 : -1];	/* 7420 */
/* remoteEn은 기존 예약(0) 자리라 SETTINGS_LAYOUT_VER을 올리지 않는다 — 올리면 업그레이드 시 설정 전체 초기화.
 * 옛 settings.dat의 0 = OFF(기본값)로 그대로 해석된다. */

/* COMM_CFG/SETTINGS 필드 배치가 바뀔 때마다 값을 올린다(연/월). 크기가 같아도 재초기화 유도 */
#define SETTINGS_LAYOUT_VER		0x2610u

typedef struct {
	uint16_t	wiring;	// 0:3p4w(3LN,3CT), 1:3p3W(2CT):2LL,2CT, 2:3P3W(3CT):2LL,3CT, 3:1P2W, 4: 1P3W 5 : Simulation
	uint16_t	_r0;	/* fd[0] padding */
	uint32_t	vnorm;	/* fd[0].vnorm 와 동일 */
	uint32_t	PT1;
	uint16_t	PT2;
	uint16_t	r1;
} PT_DEF;	/* 16 bytes: wiring, _r0, vnorm, PT1, PT2, r1 */

typedef struct {
	uint16_t	inorm;		/* 정격전류 In: CT1 대비 % (In(A)=CT1*inorm/100) */
	uint16_t	CT1;
	// CT Type
	uint16_t	CT2;
	uint16_t	nTurns;
	uint16_t	I_start;
	uint16_t	ct_dir[3];
	uint16_t	rogowskiParam;	// unused
	int16_t		phaseOfs[3];
	uint16_t  	zctType, zctScale;
	uint16_t	r2[2];
} CT_DEF;

/* inorm(정격전류)은 CT1 대비 %로 저장 → 실제 정격전류 In(A) */
#define CT_INORM_A(id)	((float)db.ct[id].CT1 * db.ct[id].inorm / 100.0f)

/* freq는 enum으로 저장(0:60Hz, 1:50Hz) → 실제 주파수(Hz) */
#define FREQ_HZ(f)	((f) == 0 ? 60 : 50)

typedef struct {
	uint16_t	VA_type;
	uint16_t	PF_sign;
	uint16_t	interval;     //0:1,1:5,2:15,3:30,4:60
	uint16_t  	Iload;	
	uint32_t	P_target[3];	/* Target Demand #1~3 (260810 맵: 9→3ch 축소) */
	uint16_t  	backlightTime;		// 0: always, 1 ~ 15분
	uint16_t  	brightness;		// 0 ~ 9
	uint16_t  	autorotation;	// 0: hold, 1: auto rotation
	int16_t 	_rTz;				/* 예약 — Timezone은 통신 설정 SNTP 묶음(comm.timezone)으로 이동(2026-10-28) */
	uint16_t  	maxminItv;
	uint16_t  	testMode;
	uint16_t  	testMode_Period;
	uint16_t  	r[5];	/* 예약(iom을 7410에 정렬) */
} ETC_DEF;

typedef struct {
	uint16_t	level;
	uint16_t	nCyc;
	uint16_t  action;
	uint16_t  holdOffCyc;
	uint16_t  do_action;
	uint16_t  r1;
} PQEVENT;

typedef struct {
	uint16_t holdOff;
	uint16_t level;
	uint16_t fastChange;
	uint16_t action;
} TRANSIENT_DEF;

typedef struct {
	uint16_t resolution;
	uint16_t params;
	uint16_t pre, post;
} RECORDER_DEF;

typedef struct {
	uint16_t active, interval, version;
	uint16_t chan[16];
} TREND_DEF;

typedef struct {
	uint16_t active, startDay;
	uint16_t r0[8];
} PQREPORT_DEF;

#define	MAX_ALARM_CH	124

typedef struct {
	uint16_t delay, r0[3];
	struct {
		uint16_t chan, cond, dband, do_action;
		float level;
	} set[32];
} ALARM_DEF;



typedef struct {
	uint16_t modType, _r0;	// 1,2:DIO, 3,4:RTD, 5,6:AIO, Com: 16
	
	uint16_t diType[4];	// 0:di, 1: pi
	uint16_t debounce[4];	// 1 ~ 255msec
	uint16_t piConst[4];	// 1 ~ 255msec
	uint16_t _r[14];
} IO_CFG;

#define	PQE_OC	0
#define	PQE_SAG	1
#define	PQE_SWELL	2
#define	PQE_INTR	3

/* comm + pt[9]/ct[9] — 전역 db 단일, 미터 ch는 db.pt[ch]/db.ct[ch] */
typedef struct {
	COMM_CFG	comm;
	uint16_t	freq;	// 0:60, 1:50
	uint16_t	feeder_cnt;
	PT_DEF		pt[9];
	CT_DEF		ct[9];
	ETC_DEF		etc;
	IO_CFG		iom;
} SETTINGS_SYS;

typedef struct {
	union {
		struct {
			COMM_CFG	comm;
			uint16_t	freq;	// 0:60, 1:50
			uint16_t	feeder_cnt;
			PT_DEF		pt[MAX_CH];
			CT_DEF		ct[MAX_CH];
			ETC_DEF		etc;
			IO_CFG		iom;
		};
		uint8_t		_sys_rsv[sizeof(SETTINGS_SYS)];
	};
//	FLOW_SETTING	f_setting[MAX_FLOW];
	//uint16_t _r4[9], crc;
} SETTINGS;

//typedef struct {
//	uint16_t header[4];
//	struct {
//		uint16_t almChan;
//		uint16_t state;
//		uint16_t count;
//	} alm[32];
//} ALARM_DEF;


//// 1초 읽어서 10분 데이터 생성(Freq) 
//typedef struct {
//	uint32_t ts10m;
//	uint32_t count, FreqErr[2];
//} QualDataFreq;

//// 1초 데이터 읽어서 10분 데이터 만든다 
//typedef struct {
//	uint32_t ts, count10m;
//	int   Uerr[3][2], UbalErr, UthdErr[3];
//	float U[3], I[3], Uthd[3], Ithd[3], Ubal;
//	float W[3], PF;
//	
//	float	Us[3], Is[3], UthdS[3], IthdS[3], UbalS;	
//	float	Ws[3], PFs;
//} QualData;

#ifdef VQ_VAR_V0

typedef struct {
	uint16_t	err, _res;
	float	var;
} QualVariation;

typedef struct {
	// Event
	uint16_t	evtCount[12];	// 10분 동안 발생한 sag, swell Count, interruption
	// Freq
	QualVariation	Freq1;
	QualVariation	Freq2;
	
	QualVariation	Volt1[3];
	QualVariation	Volt2[3];
	
	QualVariation	Voltbal;
	QualVariation	VoltThd[3];
	QualVariation	VoltHd[3];
	QualVariation	Pst[3];
	QualVariation	Plt[3];
	QualVariation	Svolt[3];	
	// U
	//uint16_t 	Uerr[2][3], UbalErr, UthdErr[3], UhdErr[3], PstErr[3], PltErr[3], SvoltErr[3];	
	//float 	  UVar[2][3], UbalVar, UthdVar[3], UhdVar[3], PstVar[3], PltVar[3], SvoltVar[3];	
} QualVarData;

#else

typedef struct {
	uint32_t	err;
	float	var;
} QualVariation;

typedef struct {
	// Event
	uint32_t sag[4];
	uint32_t swell[4];
	uint32_t shortIntr[4];
	uint32_t longIntr[4];
	uint32_t rvc[4];
	
	// Freq
	QualVariation	Freq1;
	QualVariation	Freq2;
	
	QualVariation	Volt1[3];
	QualVariation	Volt2[3];	
	
	QualVariation	Voltbal;
	
	QualVariation	VoltThd[3];
	QualVariation	VoltHd[3];
	QualVariation	Pst[3];
	QualVariation	Plt[3];
	QualVariation	Svolt[3];	
} QualVarData;

#endif

typedef struct {
	float	freq, U[3], Ubal[2]; 	// Uthd[3], Uhd[3][24];	// 2 ~ 25
	float Pst[3], Plt[3], Svolt[3];
	//
	float	I[3], In, Ibal[2];
	float temp[5];
	// 
	float	PF, dPF;
	//
	float	P[2], Q[2], S;
	//int initEgy, accTime;
	//ENERGY_REG64 ereg;
} QualSumData;


// 10분단위 평균
typedef struct {
	uint32_t startTs, endTs;	// 생성시간	
	uint32_t count10s;	// 주파수데이터 수 
#ifdef _QUAL_TEST
	uint16_t ts10[6];		// 10s 단위 sample data, -1 no data
	float Freq[6];	
#else	
	uint16_t ts10[60];	// 10s 단위 sample data, -1 no data
	float Freq[60];	
#endif	
	float U[3], Uthd[3], Ubal[2], Uhd[3][24];	// 10분 평균 데이터
	float Pst[3], Plt[3], Svolt[3];
	// 10분간 발생한 이벤트 추가(19.5.13)
	uint16_t	sag[4], swell[4], shortIntr[4], longIntr[4], rvc[4];
} QualAvgData;


typedef struct {
	float I[3], In, Ibal[2];	// 10분 평균 데이터
	float temp[5];
	float PF, dPF;
	float P[2], Q[2], S;
	//
	ENERGY_REG64 ereg;
} QualAvgExpData;


typedef struct {
	float	I[3], In, Ithd[3], Itdd[3], Ibal[2], kf[3];
} LogData;

// 10분 data
typedef struct {
	uint32_t ts10m, ts10s;	// 비교용 타이머 
	uint32_t count10m, count10s;		// 10분 평균 위한 데이터 카운트 
	QualAvgData avg;	// 10분 평균
	QualAvgExpData avgExp;
	QualVarData var;	// 10분 단위 varariation  갱신
	// 평균값
} QualData10m;

#ifdef VQ_VAR_V0

typedef struct {
	uint32_t startTs, endTs;	
	uint16_t year, woY, complete, compliance;
	//uint32_t bIx;		// bCount: 10분 데이터 카운트
	uint32_t count10s, count10m;	// var계산 위한 10s, 10m 카운트  
	QualVarData var;
} QualWeek;

#else

// size: 296 -> 300
typedef struct {
	uint32_t startTs, endTs;	
	uint32_t complete, compliance;
	uint32_t count10s, count10m;	// var계산 위한 10s, 10m 카운트  
	QualVarData var;
	uint32_t evtCount;	
} QualWeek;

#endif

// 주파수1: +1 ~ -1%, 99.5%/W
// 주파수2: +4 ~ -6%, 100%/W
// 전압1: +10% ~ -10%, 95%/W
// 전압2: +10% ~ -15%, 100%/W
// 불평형률: 2%, 95%
// THD: 8%, 95%/W
// Harmonics: 5th:6%, 7th:5%, 11th:3.5%, 13th:3%, 95%

#define	N_QUAL_WEEK	1008

typedef struct {
	char	qlfn[64], qwfn[64], qwfnLast[64];
	QualSumData		qsum;
	QualData10m		q10m;
	QualWeek			qw;
	int	tsChanged;
} QualLogData;

typedef struct {
		int16_t full, ix, st;
		float buf[120], sum, mean;
} RVC_DEF;


// alarm
typedef struct {
	uint8_t timer;
	uint32_t startTs, endTs;
	uint16_t chan, cond;
	float level;
} LOC_ALM;

typedef struct {	
	uint64_t Ts;
	uint16_t eType, mask;
} PQ_EVT_Q;

typedef struct {
	uint16_t fr, re;
	PQ_EVT_Q	Q[8];
} PQ_EVT_CAP_Q;

typedef struct {
	uint64_t startTs, endTs;
	uint16_t mask, type;
	uint32_t Val[3];
} PQ_EVENT_INFO;


typedef struct {
	PQ_EVT_CAP_Q wQ, rQ;
	PQ_EVENT_INFO	inf[4];	// OC, SAG, SWELL, NTR
} PQ_EVENT;


typedef struct {
	uint8_t  enable, errCnt;
	uint16_t count, limit;
} WDT_DATA;


typedef struct {
	int count;
	uint32_t ts10m;
	
	float Ucfsum[3], Uppcfsum[3],  Icfsum[3];
	float Uthdsum[3], Uppthdsum[3], Ithdsum[3], Itddsum[3], Ikfsum[3];
	uint16_t Uhdsum[3][24], Upphdsum[3][24], Ihdsum[3][25];  
	
	float	Ucf[3], Uppcf[3], Icf[3];
	float Uthd[3], Uppthd[3], Ithd[3], Itdd[3], Ikf[3];
	uint16_t	Uhd[3][24], Upphd[3][24], Ihd[3][24];
} HarmonicsData;

typedef struct {
	// 64bit
	//uint64_t swellTimer;			
	//uint64_t elapT[48];			
	struct tm tod, temptm;
	uint16_t woY;	// week of ther year
	uint64_t blTimer;	// backlight timer	
	//uint64_t r64[6];
	// 3P3W에서 phase ordering이 다른다 
	float	U[3], U_1012[3], I[3], In, Is, Itot; // I1, I2, I3, In, Isum, I-total
	float	fU[3], fI[3];
	// Power
	float	P[4], Q[4], S[4];
	float	fP[4], fQ[4], fS[4];	// fundamental Power
	
	//
	uint32_t	irqstat0, irqstat1;
	uint32_t	irqmask0, irqmask1;
	//
	uint16_t online;	// 
	uint16_t online2;	// alarmProc에서 사용
	uint16_t online3;	// maxMin 함수에서 사용
	//
	uint16_t vFS, zxCnt, zxCntLast;
	uint64_t zxMonCnt;
	// sag, swell
	uint16_t sagSt, sagMask, sagEn, sagCyc, sagRetMask;
	uint16_t swellSt, swellMask, swellEn, swellCyc, swellRetMask;
	uint16_t ocSt, ocMask, ocEn, ocCyc, ocRetMask;	// 2020-3-12	
	uint32_t sagLevel, swellLevel, sagRetLevel, swellRetLevel, ocLevel, ocRetLevel;	
	
	// intr 
	uint16_t intrSt, intrMask, intrEn;
	uint32_t intrLevel;
	uint64_t zxTs;
	
	PQ_EVENT pqe;
	uint16_t sagHoldOff, swlHoldOff, ocHoldOff;
	//
	// control data
	// 
	//int 	meterStart;
	//int		viSumF, viSumIx, viSumCnt;
	uint16_t sumCnt, sumMax, nFastRMS;	// RMS 샘플수
	uint16_t pwrSumF, pwrSumIx, pwrSumCnt, reserved0;
	float	Usum[3];
	float	Isum, Insum, Issum;
	float	Tempbuf;		
	//int		tempSumF, tempSumIx, tempSumCnt;		
	// 누적(4), 현월(4)
	//double kWh[8], kvarh[8], kVAh[2], FkWh[2], Fkvarh[2];			
	float	vscale, iscale, wscale, alphaConst, wh_scale;	
	float	wv_vscale, wv_iscale, wv_vreverse, wv_ireverse;	
	uint32_t pthreshold;
	uint16_t pga_vgain, pga_igain, pga_ingain;
	// add pulse config
	uint16_t	CFxDEN;
	//
	float Uangle[3], Iangle[3];	// xAB, xBC, xAC
	float UIangle[3];	// Va-Ia, Vb-Ib, Vc-Ic
#ifdef _ANGLE_AVERAGE	
	float UangleSum[3][2], UIangleSum[3][2], IangleSum[3][2];
#endif
	//
	float freq[3];
	int periodSum[3];	
	//
	// demand
	//
	uint16_t dInterval, dInterval15m;		// 설정치 
	uint16_t mInterval, mInterval15m;
	uint32_t dmdTs, dmdStartTs, dmdEndTs;
	float dmdI[3];
	float dmdlastkwh;
	float dmdP[2], dmdQ[2], dmdS[2];	// 구간시작 시점 전력량(start, stop)
	float	dtP, dtQ, dtS;		// 변화율
	//
	// demand 15m, 화면표시용 
	//
	uint32_t dmdTs15m, dmdEndTs15m, dmdStartTs15m, dmdTs1H;
	float	dmdP15m[2];
	//
	//float	kWh[2], kvarh[2], kVAh[2], FkWh[2], Fkvarh[2];			
	
	// min, max
	//MAXMIN	maxmin;	
	// calibration
	uint16_t mmChangeF, calEn, calDcOs;
	float	vref, iref, inref, tref;	/* tref: Temp-ref(7463, ℃) — Temp Cali 기준온도 */
	
	// alarm
	uint16_t tmrEn[48];
	uint16_t almStat[48];	
	//TIME_STAMP almTs[48];
	
	// fft, wave sampling
//	uint16_t wfr, wre;
//	float	vrms[3], irms[4];	// real-time RMS
//	float	thd[7];	
	// 
	uint32_t et1, et2, etmax;
	
	// reqComSetting
	//uint16_t	commCmd[5];
	uint16_t rstEgy, rstDemand, rstMaxMin, rstAlmList, rstEvtList, rstIticList;
	uint16_t factReset, saveSetting, rebootFlag, runFlag, wdtEn;	// 공장초기화 후 재부팅, 저장 후 재부팅, 강제 재부팅
	uint16_t daqEnable;
	//
	// eepTask
	//
	uint16_t w_energy, w_demand;
	uint16_t w_minmax, w_alarm, w_event, w_settings;
	uint16_t w_almsetting, w_ethsetting;
	uint16_t w_iomsetting, w_pulseinput;
	// 16-11-23 : reboot req	
	uint16_t w_reboot;
	
//	void   *ptod;
//	void   *psettings;
//	void	 *palmsettings;
//	void   *pethsettings;
//	void   *piomsettings;
//	void   *ppulse;
	

	// io module
	uint16_t ctrlFlag, cmId, cpoint, ccmd;
	uint16_t almMod, almPoint;
	// pi point
	uint16_t piInitF[2];
	uint16_t piLastData[2][8];
	float piReg[2][8];
	uint32_t piAccm[2][8];		
	//uint8_t upConfig[4], retry[4], soeFlag[3], soeFr[3];		
	//uint16_t fr, re, count, seq;
	//SOE_DATA soe[15];
	//
	uint16_t r0;
	float	inoload;
	uint16_t vrmsCmpCnt[3];
	
	// 
	uint16_t rmsCalcF, pwrCalcF, thdCalcF;
	uint16_t rmsInit, energyInit, phMode, phDelay; 
	uint16_t vrmsError;
	// 2017-11-22 : sag-swell event 용
	uint16_t evtMod, evtPoint;
	uint64_t startSagTick, lastSagTick;
	uint64_t lastSwellTick[3], startSwellTick;
	uint16_t swellCnt[3];
	//
	uint16_t revPhase;
	ENERGY_FREG	Ereg;	
	float vload[3], iload[3];	
	// ADE900 Calibration
	int32_t wh[3], varh[3], vah[3];
	uint8_t	wCalF[8];	// 0: Global, 1:U, 2: I, 3: Phase, 4: Power, 5: In

	// RVC
	RVC_DEF rvc[3];
	int rvcCount;
	float rvcThres[2], rvcHyst[2];
	// Transient
	int TrVTrg, TrCTrg;
	//
	float	freqLo[2], freqHi[2];
	float	uLo[2], uHi[2];
	
	// alarm
	uint8_t almTimer[32];
	ALARM_LOG	alog;
	//char	pqpath[64], path2[64] ;
	//char	qualWeekFN[64], qualLogFN[64];
	WAVEFORM_GUI	wvGUI;	// LCD에서 waveform 표시위해 그린다
	
	// 최대 32 task
	WDT_DATA	wdtTbl[32];
	//
	uint16_t	trendChanged[4];
	//
	// Freq Calculation
	//
	int		freqSel;
	float freq1sum;
	int 	freqCount1s;
	//
	HarmonicsData hmd;
	// 시간대별 에너지 로그 생성
	uint32_t egyTs1H, egyTs1D;
	uint32_t egyStartTs1H, egyStartTs1D;
	uint32_t egyBuf[4];
	// 
	uint32_t maxminTs;
	//
	uint16_t battVolt, battMode;
	//
	float	Ig, igscale;
	float	I_start;
	float	In1;
	float	In_offset[2];					// y axis : 입력 전류시 In offset
	float	In_offset_I[2];					// x axis : 평균 전류 크기
	float	In_Slope;						// 기울기 
} CNTL_DATA; 


/* METER_CAL(EEPROM cal) 의 배열 차원은 채널 수와 무관하게 CAL_CH_MAX 로 고정한다.
 * 2CH/3CH 빌드가 같은 크기(836B)·같은 오프셋을 갖게 하려는 것 — 부트로더는 단일
 * 바이너리로 두 기종을 모두 다루므로 레이아웃이 갈리면 mac/sn 을 못 읽는다.
 * 실제로 쓰는 것은 여전히 앞의 METER_CH_COUNT 개뿐이다. */
#define CAL_CH_MAX	3

typedef struct {
	/* [chip][phase][결선Z][PT2] — Z: 1P2W L1/L2/L3=0/1/2, 그 외=phase / PT2: [0]=x1(PT2>=150), [1]=x2(PT2<150) */
	int32_t		vgain[CAL_CH_MAX][3][3][2];		// phase-to-neutral (3P4W/1P2W 등)
	int32_t		vppgain[CAL_CH_MAX][3][3][2];	// phase-to-phase (3P3W)
	int32_t 	igain[CAL_CH_MAX][3];
	int32_t 	R_igain[CAL_CH_MAX][3];		// Rogowski(CT2==CT_RCT) i gain
	int32_t		Ingain[CAL_CH_MAX][3];

	int32_t		wgain[CAL_CH_MAX][3];
	int32_t		phcal[CAL_CH_MAX][3];
	int32_t		R_phcal[CAL_CH_MAX][3];		// Rogowski phase cal
	float		v_thd_offset;
	float		i_thd_offset;
	float		In_offset[CAL_CH_MAX][3];		// offset
	float		In_Slope[CAL_CH_MAX][3];		// 기울기
	float		tempOfs[CAL_CH_MAX];			// Temp 교정 오프셋(℃): IO NTC TEMP1~3 (26/11/12 칩 온도 → NTC 로 변경, TEMP4 는 ntcOfs4)
	int32_t		vdcos[CAL_CH_MAX][3], idcos[CAL_CH_MAX][3];	// waveform에서 DC offset 제거위해 사용한다

	uint16_t 	hwModel;	// 0=3CH, 1=2CH (추후 HV/Rogowski 등 확장). 콘솔 'HWMODEL <n>' 로 설정, 여기(FRAM) 저장
	uint16_t 	hwVer;	// hw version (U32->U16)
	uint16_t 	fwVer;	// fw version (U32->U16)
	int16_t 	ntcOfs4;	// NTC TEMP4 Temp 교정 오프셋(0.01℃, 2CH). 종전 _rsv(4바이트 정렬 패딩) 자리 — 크기·위치 동일(836B·부트로더 호환)
	uint8_t 	mac[4];
	uint32_t 	sn[2];
	uint16_t 	magic, crc;
} METER_CAL;

/* 2CH/3CH 빌드가 같은 크기여야 하고, 부트로더(SV300_boot/meter.h)도 같은 836B 를
 * 전제로 mac/sn 을 읽는다. 어긋나면 조용히 엉뚱한 자리를 읽으므로 빌드 때 잡는다. */
typedef char meter_cal_size_check[(sizeof(METER_CAL) == 836) ? 1 : -1];


// 4400
typedef struct {
	int16_t header[2];
	int16_t sample[798];
} SAMPLE_BUF;


// 주요 metering 요소에 대해 10분 평균 제공한다 
typedef struct {
	uint32_t ts;
	float	U[3];
	float Uthd[3], Uppthd[3];
	float Ubal[2];
	float I[3], In;
	float Ithd[3], Itdd[3], kf[3];
	float Ibal[2];
	float kw[2], kvar[2], kVA;
	float PF, dPF;
	float temp[5];
	uint16_t Uhd[3][24];
	uint16_t Upphd[3][24];
	uint16_t Ihd[3][24];
	uint16_t _r[6];
} LOG_DATA;

// 금일, 전일 에너지 로그
typedef struct {
	uint32_t ts;		
	struct {
		uint32_t kwh, kvarh[2], kVAh;
	} egy[24];
	uint16_t _r[4], magic, crc;
} ENERGY_LOG;

/* 15분 슬롯(96) 에너지 아카이브 로그 — METER_DEF 밖 별도 전역(Modbus 맵 무영향).
 * elog(24시간)는 Modbus This/Last-day 표시용 그대로 두고, 월 아카이브는 이 15분 로그로 기록. */
typedef struct {
	uint32_t ts;			/* 당일 시작 epoch(로컬) */
	struct {
		uint32_t kwh, kvarh[2], kVAh;
	} egy[96];			/* q = tm_hour*4 + tm_min/15, 0..95 */
	uint16_t _r[4], magic, crc;
} ENERGY_LOG15;			/* 1552B */

typedef struct {
	ENERGY_LOG15 log[2];	/* [0]=today, [1]=전일(아카이브 대기) */
	uint32_t buf[4];		/* 15분 기준선(EGY_TOTAL 스냅샷): kwh/kvarh_imp/kvarh_exp/kVAh */
	uint32_t lastQ;			/* 마지막 기록(누적) 슬롯(0..95) */
	uint32_t lastQstore;	/* 마지막 flash 저장 슬롯 — today파일 저장을 정각에서 2분 비켜 기록 */
	uint32_t dayMday;		/* 일 변경 추적(tm_mday) */
	uint32_t dayStartTick;	/* 당일 시작 sysTick1s(+3분 지연 아카이브 타이머) */
	uint32_t pendArch;		/* 전일 아카이브 지연 대기 플래그 */
} EGY15_CH;
extern EGY15_CH egy15[METER_CH_COUNT];

typedef struct {
	uint32_t ts;
	float	DP_P_Log[96];
	uint16_t _r[6];
} DEMAND_LOG;	


// 2018-9-3 이후 버전
typedef struct {	
//	uint16_t type, dbFlag, subType, r2;
	uint16_t diStatus[4];	
	uint32_t piData[4];		// 32bit 데이터
//	uint16_t doStatus[8];	// 6개만 사용, 2개는 예비
//	uint16_t r0[8];				// do Count  증설
	float    aiData[4];
//	uint16_t aoData[2];
//	uint16_t r1[6];				// do Count  증설
} IOM_DATA;

/* g7000: 예전 EXT_IO_DATA 래퍼는 제거됨. 채널별 I/O 스냅샷은 METER_DEF.iom (IOM_DATA)만 사용. */

// IO_MODULE Memory Map
typedef struct {
	uint16_t diStatus[8];
	uint16_t piData[8];		// 
	uint16_t doStatus[8];
	uint16_t r0[8];	
	float    aiData[4];
	uint16_t aoData[8];
	uint16_t type, dbFlag, subType, r1;
} IOS_DATA;	

typedef struct {
	uint64_t ts;
	uint16_t status;
	uint16_t index;
	uint16_t r0[2];
} SOE_DATA;

typedef struct {
	IOS_DATA io;	
	uint16_t count, r0[3];
	SOE_DATA sd[16];
	IO_CFG	 cfg;
} IOM_MEM_DEF;

#define	STS_ERROR	1
#define	STS_OK		0


typedef struct {
	uint16_t sn[6];
	uint16_t mac_msb[2];
	uint16_t mac[4];
	uint16_t ipAddr[4];		// dhcp or static ip
	uint16_t hwModel;		// 7086 HW MODEL(260812): 0=3CH, 1=2CH (확장 예정)	<- pcal->hwModel
	uint16_t hwVer;			// 7087
	uint16_t fwVer;			// 7088
	uint16_t fwBuildYear;
	uint16_t fwBuildMon;
	uint16_t fwBuildDay;
	uint16_t HeartBit;
	uint16_t mBusRxCnt;
	uint16_t Alarm_sts;	/* CH0 METER_INFO 공통 — ACK는 pInfo 경유, 추후 [3] 확장 가능 */
	uint16_t Event_sts;
//	uint16_t r1[41];
	uint16_t RSTP_sts[2];
	uint16_t SNTP_sts;
	uint16_t DEV_sts;
	uint16_t NET_sts;
	uint16_t TOT_sts;		// 7101
	uint16_t feeder_cnt;	// 7102 feeder count(PT/WIRING MODE COUNT) — FW가 wiring으로 산출(읽기전용)	<- countFeeders()
	uint16_t r1[7];			// 7103~7109
} METER_INFO;


#define FS_MSG_CNT	32

#define FS_MSG_DATA_SZ	32

typedef struct {
	char fname[64];
	char mode[4];		/* "w","wb","ab","ff","af","al","rm" */
	int	 argv;
	void *pbuf;			/* useData==0 일 때만 유효(대용량 wb) */
	int	size;
	uint8_t data[FS_MSG_DATA_SZ];
	uint8_t useData;
} FS_MSG;

typedef struct {
	int fr, re;
	OsTaskId tid;
	FS_MSG	mQ[FS_MSG_CNT];
} FS_Q;


typedef struct {
	uint16_t cmd[50];
} COMMANDS;



#define	N_BRANCH	54


typedef struct {
	// 8
	uint16_t		hbeat;
	int16_t			temp;
	uint16_t		freq;
	uint16_t		ver;
	uint16_t		co2;
	uint16_t		r1[3];
	// 8
	uint16_t		int_sts;
	uint16_t		feeder_sts[55];
} AI_STATUS;

typedef struct {
	uint32_t		Vn_average;		
	uint32_t		Vl_average;
	uint16_t		Vn_unbal;
	uint16_t		Vl_unbal;
} TOTAL_VOLT_DATA;

typedef struct {
	uint32_t		Vn;
	uint32_t		Vl;
	uint16_t		Vn_unbal;
	uint16_t		Vl_unbal;
} PHASE_VOLT_DATA;

typedef struct {	
	TOTAL_VOLT_DATA		tot;
	PHASE_VOLT_DATA		phase[3];
	uint16_t 	r0[4];
	uint16_t  sag[6], swell[6];
	uint16_t 	r1[16];
} AI_VOLT;

typedef struct {
	uint16_t		type;
	uint16_t		Ileak;
	uint32_t		In;
	int32_t			Pwatt;
	int32_t			Qvar;
	uint32_t		Sva;
	int16_t			pf;
	uint16_t		r1;
	uint16_t		Iub;
	uint16_t		thd;
	uint16_t		reserved[2];			
} COMM_FEEDER_DATA;


typedef struct {
	uint32_t		Vn;
	uint32_t		In;
	int32_t			Pwatt;
	int32_t			Qvar;
	uint32_t		Sva;
	uint16_t		Vub;
	uint16_t		Iub;
	uint16_t		ph;
	int16_t			pf;
	uint16_t		thd;
	uint16_t		r1;
} PHASE_FEEDER_DATA;


typedef struct {
	uint32_t		In;
	int32_t			Pwatt;
	uint16_t		ph;
	int16_t			pf;
	uint16_t		thd;
	uint16_t		r1;
} PHASE_FEEDER_DATA_SM;

typedef struct {
	COMM_FEEDER_DATA	comm;
	PHASE_FEEDER_DATA	phase[3];
} AI_FEEDER;

typedef struct {
	COMM_FEEDER_DATA	comm;
	PHASE_FEEDER_DATA_SM	phase[3];
} AI_FEEDER_SM;

typedef struct {
	uint32_t		Vn;
	uint32_t		Vl;
	uint32_t		In;
	uint32_t		Pwatt;
	uint32_t		Qvar;
	uint32_t		Sva;
	uint16_t		Vub;
	uint16_t		Iub;
	uint16_t		ph;
	int16_t			pf;
	uint16_t		thd;
	uint16_t		resered;		
} PHASE_INPUT_DATA;

typedef struct {
	uint32_t		In;
	uint32_t		Pwatt;
	uint32_t		Qvar;
	uint32_t		Sva;
	int16_t			pf;
	uint16_t		Vub;
	uint16_t		Iub;
	uint16_t		thd;
	uint16_t		Ileak;
	uint16_t		reserved[13];		
} COMM_INPUT_DATA;


typedef	struct {
	uint16_t		feederCount;
	uint16_t		freq;
	uint16_t		vType;
	uint16_t		r1[4];			
	uint16_t		pf_sign;
	uint16_t		va_type;
	uint16_t		r4[5];			
	uint16_t 		protocol;
	uint16_t		mbusId;
	uint16_t		ip[2];
	uint16_t		gw[2];
	uint16_t		sm[2];
	uint16_t		port;
	uint16_t		mac[2];
	uint16_t		comm485_enable;
	uint16_t		comm485_baud;
	uint16_t		r2[5];

	uint32_t		ai_alarm_level;
	uint32_t		deadband;
	uint32_t		pt_1st;
	uint32_t		pt_2nd;
	uint32_t		sag_level;
	uint32_t		swell_level;
	uint16_t		sag_period;
	uint16_t		swell_period;
	uint16_t		r3[6];
	
	uint16_t		demand_time;
	uint16_t		demand_level1;
	uint16_t		demand_level2;
	uint16_t		demand_level3;
} SET_CONFIG;

typedef struct {
	uint16_t		type;
	uint16_t		ct_1st;
	uint16_t		ct_2nd;
	uint16_t		ct_turn;
	uint16_t		ch[3];
	uint16_t		st_current;
	uint32_t		ocr_level;
	uint32_t		demand_target;
	uint16_t		demand_alarm_use;
	uint16_t		demand_do_id;
	uint16_t		demand_do_pnt;
	uint16_t		r1[5];
} SET_FEEDER;

typedef struct {
	uint32_t		sum_kwh;
	uint32_t		nowM_kwh;
	uint32_t		lastM_kwh;

	uint32_t		sum_kvarh;
	uint32_t		nowM_kvarh;
	uint32_t		lastM_kvarh;

	uint32_t		sum_kvah;
	uint32_t		nowM_kvah;
	uint32_t		lastM_kvah;
}WH_FEEDER;

typedef struct {
	uint16_t	reserved;
	uint16_t	year;
 	uint16_t	month;
	uint16_t	day;
	uint16_t	wday;
	uint16_t	hour;
	uint16_t	minute;
	uint16_t	second;	
} NT_DATETIME;


typedef struct {
	// input register
	AI_STATUS    ai_sts;	// 0
	AI_VOLT			 ai_volt;	// 64
	AI_FEEDER_SM ai_feeder[N_BRANCH]; // 120 ~ 2279
	AI_FEEDER_SM ai_incoming; // 2280 ~ 2319
	uint16_t 		r0[80];	// 2320 ~ 2399
} MGEM_SMALL_DATA;

typedef struct {
	struct {
		uint32_t dmdI;
		uint32_t dmdMaxI;
		uint32_t dmdW;
		uint32_t dmdMaxW;
	} phase[3];
	struct {
		uint32_t dmdTotI;
		uint32_t dmdTotMaxI;
		uint32_t dmdTotW;
		uint32_t dmdTotMaxW;
		uint32_t dmdTotPW;
	} total;	
} DEMAND_DATA;

typedef struct {
	// input register
	uint16_t 		r3[20];		// 2400 ~ 2419
	AI_FEEDER	  ai_feeder[N_BRANCH]; // 2420 ~ 5875
	AI_FEEDER	  ai_incoming; // 5876 ~ 5939
	uint16_t 		r0[60];	// 5940 ~ 5999
	DEMAND_DATA dmd[N_BRANCH];// 6000 ~ 7835
	uint16_t 		r1[164];	// 7836 ~ 7999
	WH_FEEDER		wh[N_BRANCH];	// 8000 ~ 8971
	WH_FEEDER		wh_incoming;	// 8972 ~ 8989
	uint16_t    r2[10];				// 8990 ~ 8999
} MGEM_FULL_DATA;

typedef struct {
	// holding register
	NT_DATETIME	date;		// 0
	uint16_t		r0[112];
	uint16_t		demand_reset;	// 120
	uint16_t		db_write_enable;	// 121
	SET_CONFIG	set_cfg;	// 122
	uint16_t 		r1[62]; // 178 ~ 239
	SET_FEEDER	set_feeder[N_BRANCH];	// 240 ~
	uint16_t    r2[80];
} MGEM_SETTING;

// sizeof(MGEM_DATA) = 10,400
typedef struct {
	MGEM_SMALL_DATA sm;	// small meter (0 ~ 2300)
	MGEM_FULL_DATA  fm;	// full meter+WH (2400 ~ )
	MGEM_SETTING    db;
} MGEM_DATA;


/* ---------------------------------------------------------------------------
 * Simple map — memorymap/SV300 memory map_260626.xlsx '#1,2,3 Simple' 시트
 *  Modbus FC 3,4 / base 50000 / word(uint16_t) 단위 주소
 *
 *   50000              SMP_COMMON     common     20w
 *   50020 + 100*n      SMP_CHANNEL    ch[n]     100w  × MAX_CH  (260812: Angle U/I 추가)
 *   50920 + 246*n      SMP_HARMONICS  harm[n]   246w  × MAX_CH
 *   53134              end
 *
 *  1P: #1~#9 사용, 3P: #1~#3 사용 (사용 안 하는 채널은 0)
 *  값은 '#1~3CH modbus' 시트 = METER_DEF(meter[n]) 에서 복사해 채운다.
 *  주석의 <- 는 복사 원본 필드.
 * --------------------------------------------------------------------------- */
#define	ADD_SIMPLE_MAP		50000
#define	SMP_COMMON_WORDS	20
#define	SMP_CH_WORDS		100		/* 260812: Angle U/I 추가로 90→100 */
#define	SMP_HARM_WORDS		246
#define	SMP_HARM_ORDER		41		/* 1~41차 */

typedef struct {
	uint32_t	utc;			// 50000 Time Stamp		<- meter.utc
	uint16_t	heartBit;		// 50002 Heatbit		<- info.HeartBit
	uint16_t	hwModel;		// 50003				<- info.hwModel
	uint16_t	hwVer;			// 50004				<- info.hwVer
	uint16_t	fwVer;			// 50005				<- info.fwVer
	uint16_t	fwBuildYear;	// 50006				<- info.fwBuildYear
	uint16_t	fwBuildMon;		// 50007				<- info.fwBuildMon
	uint16_t	fwBuildDay;		// 50008				<- info.fwBuildDay
	uint16_t	serialNum;		// 50009				<- info.sn[]
	uint16_t	status;			// 50010 Status
	uint16_t	_r0;			// 50011
	float		temp;			// 50012 Internal Temp	<- meter.Temp
	uint32_t	_r1[3];			// 50014 ~ 50019
} SMP_COMMON;					// 20w

typedef struct {
	uint16_t	cbType;			// +0  CB Type
	uint16_t	cbStatus;		// +1  CB Status
	uint32_t	_r0;			// +2
	float		Freq;			// +4  Frequency			<- meter.Freq
	float		U[4];			// +6  U1,U2,U3,평균		<- meter.U[0..3] (U[3]=상전압 평균)
	float		Upp[4];			// +14 U12,U23,U31,평균		<- meter.Upp[0..3] (Upp[3]=선간전압 평균)
	float		Uangle[3];		// +22 Angle U1,U2,U3 (V Phase)	<- meter.Uangle[0..2]  (260812 신설)
	float		I[4];			// +28 I1,I2,I3,평균		<- meter.I[0..3] (I[3]=상전류 평균, cbStatus 기준)
	float		Ig;				// +36 Ig 누설전류		<- meter.Ig (맵 261110: In→Ig, 단상 피더는 0)
	float		Iangle[3];		// +38 Angle I1,I2,I3 (Cur Phase)	<- meter.Iangle[0..2]  (260812 신설)
	float		P[3];			// +44 P1,P2,P3			<- meter.P[0..2]
	float		Ptot;			// +50 P total			<- meter.P[3]
	float		Qtot;			// +52 Q total			<- meter.Q[3]
	float		Stot;			// +54 S total			<- meter.S[3]
	float		PFtot;			// +56 PF total			<- meter.PF[3]
	/* 맵 261119: kWh_exp·kVARh_exp 를 각 import 뒤에 신설 → 이후 필드 +2/+4 이동, reserved 10w→6w (블록 100w 불변) */
	uint32_t	kWh_imp;		// +58					<- egy.Ereg32[EGY_PERIOD_TOTAL]      kWh/import
	uint32_t	kWh_exp;		// +60					<- egy.Ereg32[EGY_PERIOD_TOTAL]      kWh/export
	uint32_t	kWh_imp_thisM;	// +62					<- egy.Ereg32[EGY_PERIOD_THIS_MONTH] kWh/import
	uint32_t	kWh_imp_lastM;	// +64					<- egy.Ereg32[EGY_PERIOD_LAST_MONTH] kWh/import
	uint32_t	kVARh_imp;		// +66					<- egy.Ereg32[EGY_PERIOD_TOTAL]      kvarh/import
	uint32_t	kVARh_exp;		// +68					<- egy.Ereg32[EGY_PERIOD_TOTAL]      kvarh/export
	uint32_t	kVAh;			// +70					<- egy.Ereg32[EGY_PERIOD_TOTAL]      kVAh
	float		Uunb;			// +72 Volt. Unbalance	<- meter.Ubal[0]
	float		Iunb;			// +74 Current Unbalance<- meter.Ibal[0]
	float		THD_U[3];		// +76 THD V1,V2,V3		<- meter.THD_U[0..2]
	float		THD_I[3];		// +82 THD I1,I2,I3		<- meter.THD_I[0..2]
	float		TDD_I[3];		// +88 TDD I1,I2,I3		<- meter.TDD_I[0..2]
	float		_r1[3];			// +94 ~ +99
} SMP_CHANNEL;					// 100w (260812: Angle U/I 추가로 90→100)

/* Harmonics by order — 시트 TYPE S16, 원본 hd.U/hd.I 는 [3][64] 중 1~41차만 복사 */
typedef struct {
	int16_t		U[3][SMP_HARM_ORDER];	// +0   Harmonics V1,V2,V3	<- hd.U[0..2][0..40]
	int16_t		I[3][SMP_HARM_ORDER];	// +123 Harmonics I1,I2,I3	<- hd.I[0..2][0..40]
} SMP_HARMONICS;							// 246w

typedef struct {
	SMP_COMMON		common;		// 50000
	SMP_CHANNEL		ch[MAX_CH];	// 50020 + 100*n
	SMP_HARMONICS	harm[MAX_CH];	// 50920 + 246*n
} SMP_MAP;						// 3134w (50000~53133)

/* 패딩으로 워드 배치가 어긋나면 컴파일 에러 */
typedef char smp_map_layout_check[
	(sizeof(SMP_MAP) == (SMP_COMMON_WORDS + MAX_CH * (SMP_CH_WORDS + SMP_HARM_WORDS)) * 2)
	? 1 : -1];

/* 논리 피더(pt[f]) → 물리 미터/CT슬롯 배정
 *  단상(IS_WM_1LN1CT)은 미터 하나를 CT 슬롯 0/1/2로 쪼개 쓰고,
 *  그 외 활성 배선은 미터를 통째로 쓴다. 전압은 wiring이 지정한 상(vphase).
 *  meter 인덱스가 물리 미터 수(METER_CH_COUNT)를 넘으면 valid=0 (배정 불가). */
typedef struct {
	uint8_t	meter;		/* 물리 미터 인덱스 */
	uint8_t	slot;		/* CT 슬롯 0~2 (전류상) */
	int8_t	vphase;		/* 전압상 0~2(L1/L2/L3), 3상 피더는 -1 */
	uint8_t	is3ph;		/* 1: 미터 통째(3상/2element) */
	uint8_t	valid;		/* 1: meter < METER_CH_COUNT */
} FEEDER_MAP;


//typedef struct {
//	// input register
//	AI_STATUS    ai_sts;	// 0
//	AI_VOLT			 ai_volt;	// 64
//	AI_FEEDER_SM ai_feeder[N_BRANCH]; // 120 ~
//	uint16_t 		r0[20];	// 2280 ~ 2299
//} MGEM_SMALL_DATA;

// 2016-8-24


#define	RING_SIZE					256

typedef struct {
	int	fr;
	int	re;
	struct {
		uint8_t reqId;
		uint8_t devId;
	} buffer[RING_SIZE];
} RING_BUF2;

typedef struct {
	METERING	meter;		// 0
	ENERGY	egy;		// MBAD_ENERGY_START (240w)
	DEMAND	dm;
	VQDATA  vq;
	EN50160	rpt[2];
	HARMONICS hd;
	INTERHARMONICS interhd;				// CLASS A 필수항목
	MAXMIN	maxmin;
	ALARM_STATUS alarm;
	ALARM_LIST alist;
	EVENT_LIST elist;
	PQ_EVENT_COUNT pqEvtCnt;
	WAVEFORM_L16 wv;		// MBAD_WV_REG — read 시 waveform 갱신
	LOG_DATA	 log;
	ENERGY_LOG	elog[2];
	DEMAND_LOG	dlog;

	ITIC_EVT_LIST	itic;
	ITIC_EVT_LIST	itic2;

	/* PQE/Trend/Alarm 설정 — METER_DEF에서 IOM_DATA(iom) 직전 영역( Modbus P2~P4 ) */
	PQEVENT pqevt[4];		/* 0: OC, 1: sag, 2:swell, 3: Interruption */
	TRANSIENT_DEF	transient[2];
	uint16_t _r1[12];
	RECORDER_DEF rcrd[2];
	uint16_t _r2[12];
	TREND_DEF	trend[4];
	uint16_t _r3[4];
	PQREPORT_DEF pqRpt;
	ALARM_DEF	almSet;		/* Modbus P4 알람 설정 (ALARM_STATUS alarm 과 구분) */
 
	IOM_DATA iom;		// MBAD_RW_OFF_END
	METER_INFO info;

	SETTINGS	setting;	/* comm/pt/ct/etc/iom — 파일(settings.dat) 및 P1(별도 맵) */

	COMMANDS	cmds;			/* MBAD_SET_CMD */

	EVENT_FIFO 	eventFifo;
	ALARM_FIFO	alarmFifo;	

	CNTL_DATA cntl;
	METER_CAL	cal;
	QualLogData	qdLog;
	EVENT_Q		eventQ;	// 10분 PQ 품질 리포트용 채널별 이벤트 큐
	//ENERGY_NVRAM egyNvr;
	SETTINGS	db;	// loadSettings을 통해 읽는다 
	float		almCnt;
} METER_DEF;

/* Modbus input map — base &meter[id].meter (uint16_t index), memorymap/SV300 참고
 * ENERGY 확장: 60w → 240w, 이후 필드 +180w */
#define MB_FIELD_OFF(field) \
	((uint16_t)((offsetof(METER_DEF, field) - offsetof(METER_DEF, meter)) / sizeof(uint16_t)))
#define MB_FIELD_SIZE(field) \
	((uint16_t)(sizeof(((METER_DEF *)0)->field) / sizeof(uint16_t)))

#define MBAD_ENERGY_START		MB_FIELD_OFF(egy)
#define MBAD_ENERGY_SIZE		MB_FIELD_SIZE(egy)
#define MBAD_ENERGY_U32_PERIOD	48u	/* Ereg32[period]: 4group×3mode×2sign×2w */
#define MBAD_ENERGY_U32_TOTAL	MBAD_ENERGY_START
#define MBAD_ENERGY_U32_THIS	(MBAD_ENERGY_START + MBAD_ENERGY_U32_PERIOD)
#define MBAD_ENERGY_U32_LAST	(MBAD_ENERGY_START + MBAD_ENERGY_U32_PERIOD * 2u)
#define MBAD_ENERGY_U64_START	(MBAD_ENERGY_START + MBAD_ENERGY_U32_PERIOD * ENERGY_PERIOD_COUNT)

#define MBAD_DM_START			MB_FIELD_OFF(dm)
#define MBAD_WV_REG				MB_FIELD_OFF(wv)

#define MBAD_RW_POCKET_SIZE		350u
#define MBAD_RW_OFF_END			MB_FIELD_OFF(iom)
#define MBAD_RW_OFF_START		(MBAD_RW_OFF_END - MBAD_RW_POCKET_SIZE)
#define MBAD_M1_RW_START		(ADD_ADE9000_M2 + MBAD_RW_OFF_START)
#define MBAD_M1_RW_END			(ADD_ADE9000_M2 + MBAD_RW_OFF_END)
#define MBAD_M2_RW_START		(ADD_ADE9000_M3 + MBAD_RW_OFF_START)
#define MBAD_M2_RW_END			(ADD_ADE9000_M3 + MBAD_RW_OFF_END)
#define MBAD_METER_END_M2		MBAD_M1_RW_END
#define MBAD_METER_END_M3		MBAD_M2_RW_END
#define MBAD_SETTING_M2			MBAD_METER_END_M2
#define MBAD_SETTING_M3			MBAD_METER_END_M3

#define MBAD_SETTING			MB_FIELD_OFF(pqevt)		/* P2~P4 설정(pmset) 베이스 = 6700 */
#define MBAD_SETTING_END		MBAD_RW_OFF_END			/* P2~P4 설정 끝 = iom(7050) */
/* P1 설정: device id/comm/PT/CT/ETC/IOM (SETTINGS 구조체) — R/W, save settings로 db 반영 */
#define MBAD_P1_SETTING			MB_FIELD_OFF(setting)	/* = 7110 (통신 설정 블록 시작 = DHCP) */
#define MBAD_P1_SETTING_END		MB_FIELD_OFF(cmds)		/* = 7788 (cmds 시작 = UTC) */
/* 설정 필드 → Modbus 주소(CH1 base). 예: MBAD_SET_FIELD(comm.mqttEn) = 7160 */
#define MBAD_SET_FIELD(f)		((uint16_t)(MBAD_P1_SETTING + (offsetof(SETTINGS, f) / sizeof(uint16_t))))
/* 2026-10-28 통신 설정 410워드화로 freq(7520)~iom(7760)·cmds 블록 +350 이동.
 *   cmds[0..1] = UTC Time(7788), cmds[10] = reboot(7798) ... */
#define MBAD_SET_TS				MB_FIELD_OFF(cmds)			/* UTC Time  = 7788 */
#define MBAD_SET_CMD			(MBAD_SET_TS + 10u)			/* 명령 시작 = 7798 */
#define MBAD_SET_END			(MBAD_SET_TS + 127u)		/* 명령 끝   = 7915 */
/* 메모리맵(2026-10-28) 기준 주소 고정 — 구조체가 바뀌어 주소가 밀리면 컴파일 에러 */
typedef char mbad_setting_check[(MBAD_P1_SETTING == 7110) ? 1 : -1];
typedef char mbad_cmds_check   [(MBAD_SET_TS == 7788) ? 1 : -1];
#define MBAD_CMD_FETCH_EVENT		(MBAD_SET_CMD + 38)		/* load event ALL,#1~3 = 7486 (260812: Temp-ref 삽입 +1) */
#define MBAD_CMD_FETCH_ALARM		(MBAD_SET_CMD + 42)		/* load alarm ALL,#1~3 = 7490 */
#define MBAD_CMD_FETCH_ITIC			(MBAD_SET_CMD + 54)		/* load itic  = 7502 (단일 레지스터) */
#define MBAD_CMD_FETCH_ITIC2		(MBAD_SET_CMD + 55)		/* load itic2 = 7503 (단일 레지스터) */

#define METER_MB_SETTING_REGS(m)	((uint16_t *)&(m).pqevt)


typedef struct {
	uint32_t ts;
	uint16_t type, valid;	// type : 0
	float pen[16];
} TREND_RECORD;

// 파일이 처음 만들어 지거나 중간에 Trend 정보가 변경되면 기록한다 
typedef struct {
	uint32_t ts;
	uint16_t type, version;	//
	uint16_t channel[16];
	uint16_t _r[16];
} TREND_INFO;


//typedef struct {
//	uint16_t mag[64];
//} HD_DATA;

//typedef struct {
//	HD_DATA	vhd[3];
//	HD_DATA	ihd[3];
//	// even, odd, zero, pos, neg THDs
//	uint16_t vTHDs[3][5];
//	uint16_t iTHDs[3][5];
//	uint16_t cF[3];	// crest factor
//	uint16_t kF[3];	// K factor
//	uint16_t reserved[80];
//} HARMONICS;




//typedef struct {
//	METERING	meter;
//	MINMAX		history;
//	HARMONICS	hd;
////	DEMAND		demand;
////	ALARM_LOG	alog;
////	WV16_BUF	wv;
////	ALARM_LOG	evlog;
////	EXT_IO_DATA	 iodata;
////	EXT_IO_SOE soe;	
//	SETTINGS	setting;	
////	ALARM_SET	aset;	
////	CMD_AREA	cmd;	
////	EXT_MOD_CFG	 iocfg;	// 4050	
////	uint16_t  r0[90];		// 90
//	CNTL_DATA	cntl;			// 4400
////	//uint16_t  r1[80];	
////	UTIL_AREA	util;			// 5800
//} METER_DEF;


#define	N_CMD_Q	8

typedef struct {
	int fr, re;
	uint32_t tid;
	struct {
		uint16_t s, c;
	} item[N_CMD_Q];
} CMD_Q;

typedef struct {
	char keystr[8];	// 0: "*netinf*
	uint8_t	ip[4];	// 8:
	uint8_t mac[6];	// 12:
	char host[32];	// 18:
	uint8_t sn[6];	// 50:
	uint8_t hwModel, hwVer;
	uint8_t fwVer, fwDate[3], _r[2];
} RESP_NETINF;

#define Tid_Shell		1 
#define	Tid_FFT			2 
#define	Tid_Wave		3 
#define	Tid_Rmslog		4	/* [통합] RMSLog/PostScan/Energy → Metering_Task 통합 후 미사용(롤백대비 유지) */
#define	Tid_PostScan	5
#define Tid_Energy		6	/* [통합] Metering_Task 통합 후 미사용(롤백대비 유지) */
/* [통합] 단일 Metering_Task(HIGH) wdt 인덱스 — PostScan(5) 슬롯 재사용(wdtTbl[32] 여유) */
#define	Tid_Metering	Tid_PostScan
#define	Tid_Meter		7
#define	Tid_Meter2		8
#ifdef CH3
#define	Tid_Meter3		16
#endif
#define Tid_Fs 			9
#define Tid_Trend		10
#define Tid_Iom			11
#define	Tid_SMB			12
#define	Tid_CmdProc		13
#define	Tid_Led			14
#define	Tid_GW			15

/* [26/11/20] ffind 반복 루프에서 항목마다 호출: FS 감시 카운트 갱신 + 1 tick 양보.
 *  OS_ROBIN=0 이라 FS_task(LOW)가 ffind 를 연속 수행하면 같은 LOW(IOM·웹)·LLOW(Shell)가
 *  실행되지 못해 감시 초과로 리셋됨(11/20 무한 리부팅). */
#define	FS_FIND_YIELD()	do { meter[0].cntl.wdtTbl[Tid_Fs].count++; osDelayTask(1); } while (0)

//#define _EGY_LOG_ 
//#define EGY_LOG

extern const float _pi;
extern void getFloatStr(float v, char *pbuf);
extern void getDoubleStr(double v, char *pbuf);

extern SMP_MAP		smpMapBuf[2];
extern SMP_MAP		* volatile psmpMap;

extern METER_DEF	meter[];
extern ENERGY_NVRAM egyNvr;

extern METER_CAL	*pcal;
extern SETTINGS		db;
extern SETTINGS		setting[];
extern METERING 	*pmeter;
extern SETTINGS		*pdb, *pdbk;
/* [26/11/20] 장치 시계는 UTC 로 운영: sysTick1s·RTC·모든 기록 ts·Modbus 시각 = UTC epoch.
 *  로컬 달력(tod·파일 날짜·일/주/월 경계)은 uLocalTime(UTC 입력 → 내부에서 +TZ_SEC)으로만 구한다.
 *  로컬 달력 필드를 mktime 으로 epoch 화하면 '로컬 epoch' 이므로 TZ_SEC 를 빼야 UTC. (종전: 로컬 epoch 로 운영) */
#define	TZ_SEC	((int32_t)pdb->comm.timezone * 60)
extern int checkMaxMinItv(int id);	/* meter.c — Max/Min 자동 초기화 주기 판정(0=None,1=Daily,2=Weekly,3=Monthly), 1초마다 */
extern uint16_t		*pmset;
extern METER_INFO *pInfo;
//extern CMD_AREA 	*pcmd;
//extern UTIL_AREA	*putil;
//extern WV16_DATA	*pwv;
//extern WV16_BUF	  *pwbuf;
extern WAVEFORM_L16	*pWFL16;
extern void copyModbusWaveData(int id);	/* 인자 없는 호출 방지용 prototype */
//extern ENERGY_NVRAM egyNvr;
//extern ALARM_LOG  *palog;
//extern ALARM_LOG  *pevt;
//extern ALARM_SET  *paset;
//extern FRAM_ENERGY1 *pfEnergy1;
//extern FRAM_ENERGY2 *pfEnergy2;
//extern FRAM_DEMAND	*pfDemand;
extern IOM_DATA *piom;
extern COMM_CFG *pComm;
extern IO_CFG	*piocfg;
//extern EXT_MOD_CFG *piocfg, *piobk;
//extern METER_DEF	meter;
extern CNTL_DATA	*pcntl;

extern WAVE_8K_BUF wbFFT8k[METER_CH_COUNT];
extern WAVE_PGBUF	wQ[METER_CH_COUNT];
//extern WAVE8k_PGBUF	 w8kQ;
extern WAVE_32K_BUF wbCap32k[];
//extern WAVE32k_PGBUF w32kQ;
//extern VarDataSet *pVds;
extern SAMPLE_BUF *pSp;
extern FAST_RMS_BUF rmsWin[METER_CH_COUNT];

extern DAQ_BUF	daq;

extern void copySummary(void);
extern int  buildFeederMap(FEEDER_MAP map[MAX_CH]);	/* returns 배정된 유효 피더 수 */
extern void commCfgNormalize(COMM_CFG *c);			/* 통신 설정 범위·문자열 종단 정규화 */
extern uint16_t countFeeders(PT_DEF *pt);			/* wiring != NOT_USED 개수 → feeder_cnt */
extern void copySimpleMap(void);					/* SMP_MAP(psmpMap) 갱신 */
extern void publishMeterSnap(int id);				/* METERING 스냅샷 발행(Modbus torn read 방지) */

extern int loadSettings(SETTINGS	*pdb);
extern int saveSettings(SETTINGS	*pdb);
extern void initW8kFB();
extern void initWv1024Buf();
extern int loadHwSettings(METER_CAL *pcal);
extern void storeHwSettings(METER_CAL *pcal);
extern int pushEvent(int id, PQ_EVENT_INFO *pInf);
extern void clearEventList(int id);
extern void clearIticListData(int id);
extern void updateEventCount(int mask, uint32_t *ec);

//extern void tickSet(uint32_t time, int mode);
extern void initCmdQ(uint32_t tid);
extern void _enableTaskMonitor(int id, int limit);
extern void setMeterInfo(void);
extern int loadMaxMin(void);
extern void copyEreg64(ENERGY_REG64 *, ENERGY_REG64 *);
extern void copyEreg32(int id);
extern int storeEnergy(void);
extern void applyEregEdit(int id);
extern int updateEhGrp(int id, int mode, int group, float diff);
extern int fwCheckUsrApp(uint32_t *psize);	/* [FW UPDATE] 업로드 usrApp.bin 검증(0=OK) */
extern void *fwBeginWrite(void);			/* [FW UPDATE] usrApp.bin 쓰기 시작(FILE* 반환, void*) */
extern int fwWrite(void *fh, const void *buf, int len);	/* 청크 쓰기(반환=쓴 바이트) */
extern void fwEndWrite(void *fh, int ok);	/* 종료(ok=0이면 부분파일 삭제) */
/* [26/11/19] 웹 로고 파일(LOGO_FILE) — FS.c. 각 호출이 fsFileLock 을 짧게 잡고 놓는다(HTTP 수신·송신 중에는 잠금 없음) */
extern void *logoOpenRead(uint32_t *pver);	/* 헤더 확인 후 이미지 시작 위치의 핸들, 없거나 불량이면 NULL */
extern int  logoRead(void *fh, void *buf, int len);
extern void logoClose(void *fh);
extern void *logoBeginWrite(uint32_t ver);	/* 헤더 기록 후 핸들 */
extern int  logoWrite(void *fh, const void *buf, int len);
extern void logoEndWrite(void *fh, int ok);	/* ok=0이면 파일 삭제(기본 글자 로고로) */
extern void logoDelete(void);
extern void reqReboot(int cmd);				/* smb_rtu.c: rebootFlag 세팅(지연 리부팅) */
extern uint32_t sysTick32, sysTick1s, sysTick10s, sysTick10m, sysTick15m, sysTickDemand, WM_tick32;
extern volatile uint64_t sysTick64;	/* ISR(tickHandler) 갱신 — volatile 필수, app_main.c 주석 참조 */

extern void fetchEvent(int id, int cmd);
extern void putFsQ(FS_MSG *p);
extern void fetchAlarm(int id, int cmd);
extern void fsFileLockInit(void);
extern void fsFileLock(void);
extern void fsFileUnlock(void);
extern void fsPathFromFind(char *path, const char *dir, const char *name);

/* [26/12/02] NOR EFS 조각화 대책(FS.c) — 상세는 FS.c "NOR 파일시스템 유지관리" 주석.
 *  안전한 다시 쓰기: fopen(path,"wb") 대신 fsSafeOpen(path) → fwrite → fsSafeClose(path, fp, ok).
 *  임시 파일(path+"_t")에 다 쓴 뒤에만 옛 파일을 지우므로 공간이 없어도 옛 파일이 남는다.
 *  읽기: fopen(path,"rb") 대신 fsSafeOpenRead(path) — 이름 바꾸기 중 끊긴 임시 파일을 먼저 복구.
 *  모두 호출자가 fsFileLock 을 잡은 상태(또는 부팅 초기 단일 태스크)에서 부른다. */
extern FILE *fsSafeOpen(const char *path);
extern int   fsSafeClose(const char *path, FILE *fp, int ok);
extern FILE *fsSafeOpenRead(const char *path);
extern void  fsOpenHold(int delta);		/* 오래 열어 두는 핸들(FTP·FW 업로드·로고) 수 ±1 — 조각 모음 보류 판단 */
extern void  fsMaintTick(void);			/* FS_task 루프: 남은 공간 감시 + 조각 모음 */

/* 웹 System Status 표시용(web.c /api/fsinfo) — FS_task 가 점검할 때만 갱신, 시각은 sysTick1s(UTC) */
typedef struct {
	uint32_t freeKB, checkTs;				/* 마지막 남은 공간 점검(1시간 주기) */
	uint32_t defragTs, defragMs;			/* 마지막 조각 모음 시각·소요(ms), defragTs=0 이면 없음 */
	uint32_t defragKb0, defragKb1;			/* 조각 모음 전·후 남은 공간(KB) */
	int32_t  defragRc;						/* fdefrag 반환값(0=성공) */
	uint16_t defragCnt, postponed;			/* 부팅 후 조각 모음 횟수, 열린 파일로 보류한 횟수 */
	uint8_t  valid;							/* 1 = 점검 1회 이상 */
} FS_MAINT_INFO;
extern void  fsMaintGetInfo(FS_MAINT_INFO *p);
extern void fetchItic(int id, int cmd);
extern void fetchItic2(int id, int cmd);
extern int loadEventFifo(int id);
// 2025-3-25
extern void setMeterIpAddr(uint32_t);
extern void getMeterIpAddr(uint8_t *);

/* PQ / EN50160 품질 로그 — 채널별 meter[id].qdLog */
extern void initPQHeader(int id);
extern int updateQualData(int id);
extern void pqIoTick(void);		/* FS_task 루프에서 호출: PQ 10분 파일 기록 + 하루 1회 ql/qw 정리 */
extern void writeLogData(int id, uint32_t ts);
extern void timeStampChanged(void);
extern uint32_t getQualWeekEndTs(CNTL_DATA *pcntl);
extern void updateQualReport(int meterIdx, QualWeek *pqw, int pos);
extern void getQualLogFN(char *path, int id);
extern void getQualWeekFN(char *path, int id);
extern void getQualLastWeekFN(char *path, int id);

extern volatile uint8_t g_meterReady;   /* 계측 준비완료(웹/Modbus 통신 허용) 플래그 */
extern volatile uint8_t g_wfbQuiet;      /* [Quiet Capture] 1=파형 캡처중 → CPU 워커 양보. WV_QCAP */

/* IO 보드 NTC(2CH TEMP 4점) Temp 교정 — iom.c. 3CH 는 TEMP 미탑재라 ok=0 으로 남음 */
#define NTC_CNT		4
extern float   g_ntcRaw[NTC_CNT];        /* NTC 보정 전 온도(℃) */
extern uint8_t g_ntcOk[NTC_CNT];         /* NTC 연결 여부(미연결·단락 = 0) */
extern float   ntcOfsGet(int ch);        /* TEMP1~3 = pcal->tempOfs[0~2], TEMP4 = pcal->ntcOfs4(0.01℃) */
extern void    ntcOfsSet(int ch, float ofs);

#endif
