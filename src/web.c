/*----------------------------------------------------------------------------
 * SV300 Web — CycloneTCP HTTP 서버 (confWebApp UI 이식)
 *  참조: d:\PROJECT\confWebApp (Python FastAPI Modbus 웹앱) — 화면/기능 원본.
 *  방식: 다중 페이지(Jinja) → 단일 임베디드 SPA(로그인 + Dashboard + Setup).
 *  구성:
 *   - 인증: 폼 로그인(admin ntek/0300, viewer sv300/0000) + 쿠키 세션.
 *           쓰기(명령/설정)는 admin 권한 게이트(서버측 재확인).
 *   - Dashboard: /api/dashboard?ch=N(CHn 순시, CH1~3 선택) + /api/sv300/events(3CH 알람/이벤트).
 *   - 데이터: meter[id].meter(METERING) 및 meter[id].alarm/alist/elist 직렬화.
 *   - 정적파일 폴백 없음(26/11/19): 미처리 경로는 404. 종전엔 S0:(SPI NOR) 루트 전체가 무인증 노출
 *     (예: /system/websec.d 세션 서명키). 화면은 INDEX_HTML_GZ 내장, 장비 파일 전송은 FTP 전용.
 *
 *  ★ 제한 원칙 (confWebApp과 역할 분담 — 장치 실시간 계측이 최우선):
 *   1. CSV/응답은 RAM 라이브 데이터만(web.c가 이미 읽는 실시간). FS 로그파일 파싱 금지.
 *   2. PQ/에너지 월아카이브·Trend·캡처 파일뷰어/CSV, COMTRADE, PDF 서버생성 → confWebApp(외부, FTP) 담당.
 *   3. 핸들러는 짧고 빠르게(FS락/CPU 장시간 보유 금지 → 계측·파형캡처 seam 교란 방지), 대용량 응답 지양.
 *   4. 무거운 UI(채널설정 편집·Calibration·Backup)·3단계 권한도 confWebApp에.
 *   상세: SV300/WEBSERVER_PORTING.md
 *----------------------------------------------------------------------------*/
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <math.h>

#include "core/net.h"
#include "http/http_server.h"
#include "snmp/snmp_agent.h"
#include "mdns/mdns_responder.h"
#include "hash/sha1.h"
#include "mac/hmac.h"

#include "web.h"
#include "meter.h"
#include "snmp_cfg.h"
#include "debug.h"

extern METER_DEF meter[];

/* modbus.c: 레지스터 주소로 R/W (CH1 base 0, CH2 10000, CH3 20000) */
extern int writeMemCb(uint16_t address, uint16_t value);
extern int readMemCb(uint16_t address, uint16_t *value);

static HttpServerContext webCtx;
static HttpConnection    webConns[HTTP_SERVER_MAX_CONNECTIONS];
static MdnsResponderContext webMdns;

/*============================ 세션/인증 =====================================*/
/*  ★무상태(stateless) 서명 쿠키 — 서버에 세션 테이블을 두지 않는다.
 *    토큰 = role(2hex) + exp(8hex, 만료 epoch초) + sig(16hex) = 26자
 *    sig  = HMAC-SHA1(장치키, 앞 10자리) 앞 8바이트
 *  장치키는 부팅 시 파일에서 1회 로드(없으면 생성·저장)하고, 만료는 RTC 벽시계
 *  (sysTick1s, 이벤트 타임스탬프와 동일 기준)로 판정한다.
 *  → 재부팅해도 브라우저의 기존 쿠키가 그대로 유효(재로그인 불필요).
 *  제약 1: 개별 세션 즉시 무효화 불가 — 로그아웃은 브라우저 쿠키 삭제만(LAN 전용·평문 HTTP 전제).
 *  제약 2: RTC 시각이 크게 점프하면(SNTP 최초 동기 등) 기존 토큰이 조기 만료될 수 있다.
 *          이 경우 SPA가 401을 받아 로그인 화면으로 복귀한다(web.c INDEX_HTML의 j() 참조).
 */
#define WEB_TOK_LEN    26                     /* role 2 + exp 8 + sig 16 */
#define WEB_SESS_TTL   (8u * 3600u)           /* 8시간(초, sysTick1s 기준) */
#define WEB_KEY_LEN    16
#define WEB_KEY_FILE   CONCAT3(SYS_DIR, DIRSEP, "websec.d")

#define ROLE_NONE   0
#define ROLE_VIEWER 1
#define ROLE_ADMIN  2

static uint8_t  webKey[WEB_KEY_LEN];          /* 장치 서명키(부팅 시 1회 로드) */
static uint32_t webRandState = 0x12345678u;

static uint32_t webNow(void) { return sysTick1s; }

/* xorshift32 — 장치키 생성용(LAN 설정도구 수준, 암호강도 목적 아님) */
static uint32_t webRand(void)
{
	uint32_t x = webRandState;
	x ^= x << 13; x ^= x >> 17; x ^= x << 5;
	webRandState = x;
	return x;
}

static void webRandSeed(NetInterface *it)
{
	MacAddr m = it->macAddr;
	webRandState = (uint32_t)osGetSystemTime() ^ sysTick1s ^ 0x9e3779b9u
		^ pcal->sn[0] ^ (pcal->sn[1] << 7)
		^ ((uint32_t)m.b[3] << 16) ^ ((uint32_t)m.b[4] << 8) ^ m.b[5];
	if (webRandState == 0) webRandState = 0xdeadbeefu;
}

/* 장치 서명키 로드 — 없으면 생성 후 저장. 부팅 시 1회만 호출(요청 처리 경로엔 FS 접근 없음) */
static void webKeyLoad(void)
{
	FILE *fp;
	size_t n = 0;
	const char *news = "loaded";
	uint16_t kfp = 0;
	int i;

	fsFileLock();
	fp = fopen(WEB_KEY_FILE, "rb");
	if (fp != NULL) {
		n = fread(webKey, 1, WEB_KEY_LEN, fp);
		fclose(fp);
	}
	if (n != WEB_KEY_LEN) {
		size_t wr = 0;
		for (i = 0; i < WEB_KEY_LEN; i++) webKey[i] = (uint8_t)(webRand() >> 13);
		fp = fopen(WEB_KEY_FILE, "wb");
		if (fp != NULL) {
			wr = fwrite(webKey, 1, WEB_KEY_LEN, fp);
			fclose(fp);
		}
		/* 저장 실패 = 키가 부팅마다 바뀜 → 재부팅 시 재로그인(A안이 자동 처리) */
		if (wr != WEB_KEY_LEN)
			printf("[WEB] session key SAVE FAILED (%s, wr=%u)\n", WEB_KEY_FILE, (unsigned)wr);
		news = "created";
	}
	/* 키 지문(fp) — 재부팅 전후 값이 다르면 키가 보존되지 않는 것(= 세션 유지 안 됨) */
	for (i = 0; i < WEB_KEY_LEN; i++) kfp = (uint16_t)(kfp * 31u + webKey[i]);
	printf("[WEB] session key %s (fp=%04x)\n", news, kfp);
	fsFileUnlock();
}

/* head 10자리에 대한 서명 16자리 hex 생성 — sigOut은 17바이트 이상 */
static void webSign(const char *head, char *sigOut)
{
	static const char hx[] = "0123456789abcdef";
	HmacContext ctx;
	uint8_t d[SHA1_DIGEST_SIZE];
	int i;

	hmacInit(&ctx, SHA1_HASH_ALGO, webKey, WEB_KEY_LEN);
	hmacUpdate(&ctx, head, 10);
	hmacFinal(&ctx, d);
	for (i = 0; i < 8; i++) {
		sigOut[i * 2]     = hx[d[i] >> 4];
		sigOut[i * 2 + 1] = hx[d[i] & 0xf];
	}
	sigOut[16] = 0;
}

/* out은 WEB_TOK_LEN+1 바이트 이상 */
static void webMakeToken(uint8_t role, char *out)
{
	sprintf(out, "%02x%08x", (unsigned)role, (unsigned)(webNow() + WEB_SESS_TTL));
	webSign(out, out + 10);
}

/* hex n자리 파싱 — 비 hex 문자가 섞이면 -1 */
static int hexParse(const char *s, int n, uint32_t *out)
{
	uint32_t v = 0;
	int i, c;
	for (i = 0; i < n; i++) {
		c = s[i];
		if      (c >= '0' && c <= '9') c -= '0';
		else if (c >= 'a' && c <= 'f') c -= 'a' - 10;
		else if (c >= 'A' && c <= 'F') c -= 'A' - 10;
		else return -1;
		v = (v << 4) | (uint32_t)c;
	}
	*out = v;
	return 0;
}

/* 토큰 검증 — 형식·서명·만료 확인 후 role 반환 */
static uint8_t webVerifyToken(const char *tok)
{
	char head[11], sig[17];
	uint32_t role, exp;

	if (strlen(tok) != WEB_TOK_LEN) return ROLE_NONE;
	if (hexParse(tok, 2, &role) || hexParse(tok + 2, 8, &exp)) return ROLE_NONE;
	if (role != ROLE_VIEWER && role != ROLE_ADMIN) return ROLE_NONE;

	memcpy(head, tok, 10);
	head[10] = 0;
	webSign(head, sig);
	if (memcmp(sig, tok + 10, 16)) return ROLE_NONE;
	if ((int32_t)(exp - webNow()) <= 0) return ROLE_NONE;
	return (uint8_t)role;
}

/* 요청 쿠키에서 sid=<token> 추출 */
static void cookieToken(HttpConnection *c, char *out, int max)
{
	const char *p = c->request.cookie;
	out[0] = 0;
	while (p && *p) {
		while (*p == ' ' || *p == ';') p++;
		if (!strncmp(p, "sid=", 4)) {
			int o = 0; p += 4;
			while (*p && *p != ';' && *p != ' ' && o < max - 1) out[o++] = *p++;
			out[o] = 0;
			return;
		}
		p = strchr(p, ';');
	}
}

static uint8_t webRole(HttpConnection *c)
{
	char tok[WEB_TOK_LEN + 1];
	cookieToken(c, tok, sizeof(tok));
	return webVerifyToken(tok);
}

/*============================ 응답 헬퍼 =====================================*/
static error_t w(HttpConnection *c, const char *s)
{
	return httpWriteStream(c, s, strlen(s));
}

static error_t beginJson(HttpConnection *c)
{
	httpInitResponseHeader(c);
	c->response.contentType     = "application/json";
	c->response.chunkedEncoding = TRUE;
	c->response.noCache         = TRUE;
	/* 폴링 엔드포인트는 keep-alive 유지(커넥션 재사용 → TIME_WAIT 소켓 처닝 방지).
	 * idle 점유는 HTTP_SERVER_TIMEOUT(3s)로 완화. */
	return httpWriteHeader(c);
}

/* CSV 다운로드 응답 시작 — CycloneTCP는 Content-Disposition 미지원이라
 * application/octet-stream으로 강제 다운로드(브라우저 인라인 표시 방지, 파일명=URL의 .csv). beginJson과 동일 스트리밍 */
static error_t beginCsv(HttpConnection *c)
{
	httpInitResponseHeader(c);
	c->response.contentType     = "application/octet-stream";
	c->response.chunkedEncoding = TRUE;
	c->response.noCache         = TRUE;
	return httpWriteHeader(c);
}

/* 상태코드 지정 JSON 1줄 응답(401/403/400 등) */
static error_t webJsonStatus(HttpConnection *c, uint_t code, const char *body)
{
	httpInitResponseHeader(c);
	c->response.statusCode      = code;
	c->response.contentType     = "application/json";
	c->response.chunkedEncoding = TRUE;
	c->response.noCache         = TRUE;
	c->response.keepAlive       = FALSE;
	if (httpWriteHeader(c)) return ERROR_WRITE_FAILED;
	w(c, body);
	return httpCloseStream(c);
}

/*============================ POST 본문/폼 파싱 =============================*/
static int webReadBody(HttpConnection *c, char *buf, int max)
{
	int n = 0;
	size_t r;
	size_t len = c->request.contentLength;
	if (len >= (size_t)max) len = max - 1;
	while ((size_t)n < len) {
		if (httpReadStream(c, buf + n, len - n, &r, 0)) break;
		if (r == 0) break;
		n += (int)r;
	}
	buf[n] = 0;
	return n;
}

static int hex2(int h)
{
	if (h >= '0' && h <= '9') return h - '0';
	if (h >= 'a' && h <= 'f') return h - 'a' + 10;
	if (h >= 'A' && h <= 'F') return h - 'A' + 10;
	return 0;
}

/* application/x-www-form-urlencoded 필드 추출(간이 URL 디코드) */
static int formField(const char *body, const char *key, char *out, int max)
{
	int klen = strlen(key);
	const char *p = body;
	while (p && *p) {
		if (!strncmp(p, key, klen) && p[klen] == '=') {
			const char *v = p + klen + 1;
			int o = 0;
			while (*v && *v != '&' && o < max - 1) {
				if (*v == '%' && v[1] && v[2]) { out[o++] = (char)(hex2(v[1]) * 16 + hex2(v[2])); v += 3; }
				else if (*v == '+')            { out[o++] = ' '; v++; }
				else                           { out[o++] = *v++; }
			}
			out[o] = 0;
			return o;
		}
		p = strchr(p, '&');
		if (p) p++;
	}
	out[0] = 0;
	return -1;
}

/*============================ 인증 엔드포인트 ===============================*/
static const char *roleName(uint8_t r) { return r == ROLE_ADMIN ? "admin" : (r == ROLE_VIEWER ? "viewer" : "none"); }

/* POST /api/login  (username, password) */
static error_t apiLogin(HttpConnection *c)
{
	char body[192], user[40], pass[40], tok[WEB_TOK_LEN + 1];
	uint8_t role = ROLE_NONE;

	if (strcmp(c->request.method, "POST"))
		return webJsonStatus(c, 405, "{\"ok\":false,\"error\":\"method\"}");

	webReadBody(c, body, sizeof(body));
	formField(body, "username", user, sizeof(user));
	formField(body, "password", pass, sizeof(pass));

	if (!strcmp(user, "ntek")   && !strcmp(pass, "0300")) role = ROLE_ADMIN;
	else if (!strcmp(user, "sv300") && !strcmp(pass, "0000")) role = ROLE_VIEWER;

	if (role == ROLE_NONE)
		return webJsonStatus(c, 401, "{\"ok\":false,\"error\":\"invalid\"}");

	webMakeToken(role, tok);

	httpInitResponseHeader(c);
	c->response.contentType     = "application/json";
	c->response.chunkedEncoding = TRUE;
	c->response.noCache         = TRUE;
	c->response.keepAlive       = FALSE;
	snprintf(c->response.setCookie, sizeof(c->response.setCookie),
		"sid=%s; Path=/; Max-Age=28800; HttpOnly", tok);
	if (httpWriteHeader(c)) return ERROR_WRITE_FAILED;

	{
		char b[96];
		snprintf(b, sizeof(b), "{\"ok\":true,\"user\":\"%s\",\"role\":\"%s\"}",
			user, roleName(role));
		w(c, b);
	}
	return httpCloseStream(c);
}

/* GET /api/logout — 무상태 토큰이라 서버측 즉시 무효화는 없다(브라우저 쿠키만 삭제).
 * 유출된 토큰은 만료(WEB_SESS_TTL)까지 유효 — LAN 전용·평문 HTTP 운용 전제. */
static error_t apiLogout(HttpConnection *c)
{
	httpInitResponseHeader(c);
	c->response.contentType     = "application/json";
	c->response.chunkedEncoding = TRUE;
	c->response.noCache         = TRUE;
	c->response.keepAlive       = FALSE;
	strcpy(c->response.setCookie, "sid=; Path=/; Max-Age=0");
	if (httpWriteHeader(c)) return ERROR_WRITE_FAILED;
	w(c, "{\"ok\":true}");
	return httpCloseStream(c);
}

/* GET /api/me */
static error_t apiMe(HttpConnection *c)
{
	uint8_t r = webRole(c);
	char b[96];
	if (beginJson(c)) return ERROR_WRITE_FAILED;
	if (r == ROLE_NONE) w(c, "{\"ok\":true,\"auth\":false}");
	else {
		int nch = getHwCh();	/* HWMODEL 채널 수(2/3) — 배열 크기(METER_CH_COUNT) 초과 방지 캡 */
		if (nch > METER_CH_COUNT) nch = METER_CH_COUNT;
		/* tz = 장치 Timezone(분). 장치 시각·기록 ts 는 UTC → 웹이 +tz 해서 장치 로컬 시각으로 표시(26/11/20) */
		snprintf(b, sizeof(b),
			"{\"ok\":true,\"auth\":true,\"user\":\"%s\",\"role\":\"%s\",\"nch\":%d,\"tz\":%d}",
			r == ROLE_ADMIN ? "ntek" : "sv300", roleName(r), nch, (int)pdb->comm.timezone);
		w(c, b);
	}
	return httpCloseStream(c);
}

/*============ 원격 대시보드 서명링크 (Ed25519 공개키 서명 + 장비 발급 nonce) ============
 *  연구소 합의(26/11/16). 순서:
 *   1) 서버 → GET /auth/remoteNonce
 *        → {"success":true,"nonce":<hex32>,"ttl_sec":300,"alg":"ed25519"}
 *   2) 서버가 sig = Ed25519(서버 개인키, "sv-remote/v1|{계정}|{nonce}") 로 링크 생성
 *   3) 사용자 → /dashboard/{계정}[/{언어}]?nonce=..&sig=..
 *        성공 = sid 쿠키(ID/PW 로그인과 같은 webMakeToken) + 302 "/"
 *        실패 = 302 "/"(로그인 화면). 형식·계정·nonce 없음/만료/사용됨·서명오류·횟수제한 모두 동일
 *  계정: ntek=admin, sv300=viewer 만. 언어는 무시(내장웹 단일 언어).
 *  nonce: 16바이트, RAM 최대 5개(넘치면 가장 오래된 것부터 버림), 유효 300초,
 *         검증 성공 시에만 폐기(서명 틀린 요청으로는 지우지 않음). 재부팅 시 소멸.
 *
 *  ★기본 성능 보호 — 계측·기록·통신에 영향이 없어야 한다:
 *   - 검증 1회 약 0.22s(LPC4357 실측, 11/16). 웹 연결 태스크(LOW)에서 검증 동안만
 *     우선순위를 LLOW로 낮추고, ed25519Mul 8비트(약 3ms)마다 os_tsk_pass()로 양보
 *     → FS·IOM·FTP 등 LOW 이상 태스크는 대기하지 않는다(OS_ROBIN=0이라 양보가 필수).
 *   - 값싼 검사(형식→계정→nonce 유효)를 통과해야만 서명 연산. 동시 1건, 2초에 1회.
 *   - nonce 발급 1초에 1회. 제한 초과는 연산 없이 즉시 실패.
 *   - 상태는 RAM만(FS 접근 없음). 검증 작업버퍼(~1.1KB)는 CycloneCRYPTO가 SDRAM 힙(1MB)에서
 *     할당/해제한다(CRYPTO_STATIC_MEM_SUPPORT는 이를 태스크 스택에 잡으므로 쓰지 않음 — 스택 2.5KB).
 *   - 시간 판정은 업타임(osGetSystemTime, ms) 기준 — RTC/SNTP 시각 변경과 무관.
 *  난수: LPC4357은 하드웨어 RNG가 없어 SHA-512 풀에 장치키·MAC·부팅/요청 시각(DWT 사이클)·
 *        요청 주소·서명값을 계속 섞는다. 계측 하드웨어(ADC/SSP)는 건드리지 않는다.
 */
#include "ecc/curve25519.h"
#include "ecc/ed25519.h"
#include "hash/sha512.h"

/* 연구소 운영 공개키(26/11/16 수령, poc_pub.key). 시험용 공개키는 운영 펌웨어에 남기지 않음. */
#define REMOTE_PK_IS_TEST   0
static const char REMOTE_PK_HEX[] = "89d17528f67a2815c465ed5925e502e4b345b6a7e78dc467d40375dd71a9cfa4";

#define RN_SLOTS          5
#define RN_TTL_MS         (300u * 1000u)
#define RN_ISSUE_GAP_MS   1000u        /* nonce 발급 최소 간격 */
#define RN_VERIFY_GAP_MS  2000u        /* 서명 검증 최소 간격 */
#define RN_LOG_GAP_MS     1000u        /* 실패 로그 최소 간격(UART 출력 폭주 방지) */
#define RN_YIELD_BITS     8            /* ed25519Mul 양보 주기(비트) */

#define RN_DEMCR   (*(volatile uint32_t *)0xE000EDFCUL)
#define RN_DWTCTRL (*(volatile uint32_t *)0xE0001000UL)
#define RN_CYCCNT  (*(volatile uint32_t *)0xE0001004UL)

typedef struct {
	uint8_t   n[16];
	systime_t t;          /* 발급 시각(업타임 ms) */
	uint8_t   used;
} RemoteNonce;

static RemoteNonce rnTab[RN_SLOTS];
static OsMutex     rnMutex;
static uint8_t     rnPool[64];        /* 엔트로피 풀(SHA-512 상태) */
static uint32_t    rnCtr;
static systime_t   rnLastIssue, rnLastVerify, rnLastLog;
static uint8_t     rnIssued, rnVerified, rnLogged, rnBusy;
static volatile uint8_t rnYield;      /* 1=ed25519Mul에서 양보(원격 검증 중) */

/* hex 문자열 → n바이트(대소문자 허용). 비 hex면 -1 */
static int rnHexBytes(const char *s, uint8_t *out, int n)
{
	uint32_t v;
	int i;
	for (i = 0; i < n; i++) {
		if (hexParse(s + i * 2, 2, &v)) return -1;
		out[i] = (uint8_t)v;
	}
	return 0;
}

static void rnToHex(const uint8_t *in, int n, char *out)
{
	static const char hx[] = "0123456789abcdef";
	int i;
	for (i = 0; i < n; i++) {
		out[i * 2]     = hx[in[i] >> 4];
		out[i * 2 + 1] = hx[in[i] & 0xf];
	}
	out[n * 2] = 0;
}

/* 풀에 시각·카운터·추가값을 섞는다(풀 = SHA-512(풀 || 시각들 || x)). rnMutex 안 또는 초기화 시 호출 */
static void rnStir(const void *x, size_t n)
{
	Sha512Context h;
	uint32_t t[4];
	t[0] = RN_CYCCNT;
	t[1] = osGetSystemTime();
	t[2] = sysTick1s;
	t[3] = ++rnCtr;
	sha512Init(&h);
	sha512Update(&h, rnPool, sizeof(rnPool));
	sha512Update(&h, t, sizeof(t));
	if (x != NULL) sha512Update(&h, x, n);
	sha512Final(&h, rnPool);
}

/*---- 원격 접속 기록 — PQ 이벤트 로그와 분리된 전용 기록 ----
 *  RAM 링 최근 REMOTE_LOG_KEEP(20)건: 로그인 성공 + 서명 불일치(검증까지 간 요청).
 *  파일(REMOTE_LOG_FILE)에는 성공만 추가(FS_task가 기록·20건 트림) — 서명 공격이 와도
 *  플래시 쓰기가 늘지 않게(파형 캡처 g_sdBusy·NOR 수명). 값싼 거부(형식·계정·nonce·횟수)는 개수만 센다. */
typedef struct {
	uint32_t ts;          /* sysTick1s(UTC, 이벤트와 동일 기준 — 26/11/20 장치 시계 UTC 운영) */
	uint8_t  ip[4];       /* 접속 IPv4 */
	uint8_t  acct;        /* 1=ntek, 2=sv300 */
	uint8_t  ok;          /* 1=로그인 성공, 0=서명 불일치 */
	uint16_t ms;          /* 검증 소요(ms, 양보 포함) */
	uint32_t _r;
} RemoteLogRec;
typedef char rlog_rec_check[(sizeof(RemoteLogRec) == REMOTE_LOG_REC) ? 1 : -1];

static RemoteLogRec rlog[REMOTE_LOG_KEEP];
static int          rlogHead, rlogN;          /* head=다음 기록 위치 */
static uint32_t     rlRejectCnt;             /* 부팅 후 값싼 거부 횟수 */

static void rlogPush(const RemoteLogRec *r)
{
	rlog[rlogHead] = *r;
	rlogHead = (rlogHead + 1) % REMOTE_LOG_KEEP;
	if (rlogN < REMOTE_LOG_KEEP) rlogN++;
}

/* 부팅 시 파일의 성공 기록을 RAM 링으로(rnInit에서 1회) */
static void rlogLoad(void)
{
	RemoteLogRec r;
	FILE *fp;
	fsFileLock();
	fp = fopen(REMOTE_LOG_FILE, "rb");
	if (fp != NULL) {
		while (fread(&r, sizeof(r), 1, fp) == 1)
			rlogPush(&r);
		fclose(fp);
	}
	fsFileUnlock();
}

/* 검증 결과 기록 — rnMutex 밖에서 호출. 성공만 FS_task로 파일 추가 */
static void rlogAdd(HttpConnection *c, uint8_t role, int ok, uint32_t ms)
{
	RemoteLogRec r;
	memset(&r, 0, sizeof(r));
	r.ts   = sysTick1s;
	memcpy(r.ip, c->socket->remoteIpAddr.addr, 4);
	r.acct = (role == ROLE_ADMIN) ? 1 : 2;
	r.ok   = ok ? 1 : 0;
	r.ms   = (uint16_t)((ms > 65535u) ? 65535u : ms);
	osAcquireMutex(&rnMutex);
	rlogPush(&r);
	osReleaseMutex(&rnMutex);
	if (ok) {
		FS_MSG m;
		memset(&m, 0, sizeof(m));
		strcpy(m.fname, REMOTE_LOG_FILE);
		strcpy(m.mode, "ab");
		m.pbuf = &r;
		m.size = sizeof(r);
		putFsQ(&m);		/* 내용은 큐에 복사됨(16B ≤ FS_MSG_DATA_SZ) */
	}
}

/* GET /api/remotelog (admin) — 사용 여부·거부 횟수·최근 기록(최신순) */
static error_t apiRemoteLog(HttpConnection *c)
{
	RemoteLogRec L[REMOTE_LOG_KEEP];
	char b[128];
	int i, n, head;
	uint32_t rej;

	if (webRole(c) != ROLE_ADMIN)
		return webJsonStatus(c, 403, "{\"ok\":false,\"error\":\"admin\"}");
	osAcquireMutex(&rnMutex);
	memcpy(L, rlog, sizeof(L));
	n = rlogN; head = rlogHead; rej = rlRejectCnt;
	osReleaseMutex(&rnMutex);

	if (beginJson(c)) return ERROR_WRITE_FAILED;
	snprintf(b, sizeof(b), "{\"ok\":true,\"en\":%u,\"rejected\":%u,\"log\":[",
		(unsigned)(pdb->comm.remoteEn == 1), (unsigned)rej);
	w(c, b);
	for (i = 0; i < n; i++) {
		const RemoteLogRec *r = &L[(head - 1 - i + REMOTE_LOG_KEEP) % REMOTE_LOG_KEEP];
		snprintf(b, sizeof(b), "%s{\"ts\":%u,\"ip\":\"%u.%u.%u.%u\",\"acct\":\"%s\",\"ok\":%u,\"ms\":%u}",
			i ? "," : "", (unsigned)r->ts, r->ip[0], r->ip[1], r->ip[2], r->ip[3],
			r->acct == 1 ? "ntek" : "sv300", (unsigned)r->ok, (unsigned)r->ms);
		w(c, b);
	}
	w(c, "]}");
	return httpCloseStream(c);
}

static int rnExpired(const RemoteNonce *s, systime_t now)
{
	return (systime_t)(now - s->t) >= RN_TTL_MS;
}

/* 부팅 시 1회 — webKeyLoad() 이후 호출(장치키를 풀에 섞음) */
static void rnInit(NetInterface *it)
{
	RN_DEMCR   |= (1UL << 24);	/* TRCENA */
	RN_DWTCTRL |= 1UL;			/* CYCCNTENA(이미 동작 중이면 그대로) */
	osCreateMutex(&rnMutex);
	rnStir(webKey, sizeof(webKey));
	rnStir(&it->macAddr, sizeof(it->macAddr));
	rlogLoad();
	printf("[REMOTE] signed link %s (comm.remoteEn, 7420), %d login record(s)\n",
		pdb->comm.remoteEn == 1 ? "ENABLED" : "disabled", rlogN);
#if REMOTE_PK_IS_TEST
	printf("[REMOTE] *** TEST public key in use — replace with production key before field release ***\n");
#endif
}

/* ed25519.c의 __weak ed25519Mul 재정의(CycloneCRYPTO 2.4.4 구현과 동일 + 양보만 추가).
 * 원격 검증 중(rnYield=1)에만 RN_YIELD_BITS 비트마다 같은 우선순위 태스크에 CPU를 넘긴다. */
void ed25519Mul(Ed25519State *state, Ed25519Point *r, const uint8_t *k, const Ed25519Point *p)
{
	int_t i;
	uint8_t b;

	curve25519SetInt(state->u.x, 0);
	curve25519SetInt(state->u.y, 1);
	curve25519SetInt(state->u.z, 1);
	curve25519SetInt(state->u.t, 0);

	for (i = CURVE25519_BIT_LEN - 1; i >= 0; i--) {
		b = (k[i / 8] >> (i % 8)) & 1;
		ed25519Double(state, &state->u, &state->u);
		ed25519Add(state, &state->v, &state->u, p);
		curve25519Select(state->u.x, state->u.x, state->v.x, b);
		curve25519Select(state->u.y, state->u.y, state->v.y, b);
		curve25519Select(state->u.z, state->u.z, state->v.z, b);
		curve25519Select(state->u.t, state->u.t, state->v.t, b);
		if (rnYield && (i % RN_YIELD_BITS) == 0)
			os_tsk_pass();
	}

	curve25519Copy(r->x, state->u.x);
	curve25519Copy(r->y, state->u.y);
	curve25519Copy(r->z, state->u.z);
	curve25519Copy(r->t, state->u.t);
}

/* GET /auth/remoteNonce — 인증 없음. 1초에 1회 초과 시 {"success":false} */
static error_t apiRemoteNonce(HttpConnection *c)
{
	uint8_t n[16];
	char hx[33], b[112];
	systime_t now;
	int i, slot = -1, old = 0, ok = 0;

	osAcquireMutex(&rnMutex);
	now = osGetSystemTime();
	if (!rnIssued || (systime_t)(now - rnLastIssue) >= RN_ISSUE_GAP_MS) {
		rnIssued = 1;
		rnLastIssue = now;
		rnStir(&c->socket->remoteIpAddr, sizeof(c->socket->remoteIpAddr));
		memcpy(n, rnPool + 48, sizeof(n));
		rnStir(NULL, 0);					/* 내보낸 값과 다음 풀 상태 분리 */
		/* 빈 슬롯 또는 만료 슬롯 우선, 없으면 가장 오래된 슬롯 */
		for (i = 0; i < RN_SLOTS; i++) {
			if (!rnTab[i].used || rnExpired(&rnTab[i], now)) { slot = i; break; }
			if ((systime_t)(now - rnTab[i].t) > (systime_t)(now - rnTab[old].t)) old = i;
		}
		if (slot < 0) slot = old;
		memcpy(rnTab[slot].n, n, sizeof(n));
		rnTab[slot].t = now;
		rnTab[slot].used = 1;
		ok = 1;
	}
	osReleaseMutex(&rnMutex);

	if (beginJson(c)) return ERROR_WRITE_FAILED;
	if (ok) {
		rnToHex(n, sizeof(n), hx);
		snprintf(b, sizeof(b),
			"{\"success\":true,\"nonce\":\"%s\",\"ttl_sec\":%u,\"alg\":\"ed25519\"}",
			hx, (unsigned)(RN_TTL_MS / 1000u));
		w(c, b);
	} else {
		w(c, "{\"success\":false}");
	}
	return httpCloseStream(c);
}

/* 302 "/" — tok가 있으면 세션 쿠키 발급(성공), 없으면 쿠키 변경 없음(실패 → 로그인 화면) */
static error_t remoteRedirect(HttpConnection *c, const char *tok)
{
	httpInitResponseHeader(c);
	c->response.statusCode      = 302;
	c->response.location        = "/";
	c->response.contentType     = "text/plain";
	c->response.chunkedEncoding = FALSE;
	c->response.contentLength   = 0;
	c->response.noCache         = TRUE;
	c->response.keepAlive       = FALSE;
	if (tok != NULL)
		snprintf(c->response.setCookie, sizeof(c->response.setCookie),
			"sid=%s; Path=/; Max-Age=28800; HttpOnly", tok);
	if (httpWriteHeader(c)) return ERROR_WRITE_FAILED;
	return httpCloseStream(c);
}

static void rnLogFail(const char *why)
{
	systime_t now = osGetSystemTime();
	rlRejectCnt++;
	if (rnLogged && (systime_t)(now - rnLastLog) < RN_LOG_GAP_MS) return;
	rnLogged = 1;
	rnLastLog = now;
	printf("[REMOTE] link rejected: %s\n", why);
}

/* GET /dashboard/{계정}[/{언어}]?nonce=<hex32>&sig=<hex128> */
static error_t apiRemoteDashboard(HttpConnection *c, const char *uri)
{
	char acct[8], nonceHx[40], sigHx[136], msg[64], tok[WEB_TOK_LEN + 1];
	uint8_t n[16], sig[64], pk[32], role = ROLE_NONE;
	const char *p = uri + 11;			/* "/dashboard/" 이후 */
	const char *why = NULL;
	systime_t now;
	uint32_t c0, cyc;
	int i, k, slot = -1;
	error_t e;

	/* 1) 형식·계정(값싼 검사) */
	for (k = 0; p[k] && p[k] != '/' && k < (int)sizeof(acct) - 1; k++) acct[k] = p[k];
	acct[k] = 0;
	if (p[k] && p[k] != '/')              role = ROLE_NONE;
	else if (!strcmp(acct, "ntek"))       role = ROLE_ADMIN;
	else if (!strcmp(acct, "sv300"))      role = ROLE_VIEWER;
	if (role == ROLE_NONE) why = "account";
	else if (formField(c->request.queryString, "nonce", nonceHx, sizeof(nonceHx)) != 32 ||
	         formField(c->request.queryString, "sig", sigHx, sizeof(sigHx)) != 128 ||
	         rnHexBytes(nonceHx, n, 16) || rnHexBytes(sigHx, sig, 64))
		why = "format";
	if (why) { rnLogFail(why); return remoteRedirect(c, NULL); }

	/* 2) nonce 유효 + 동시 1건 + 2초 1회 */
	osAcquireMutex(&rnMutex);
	now = osGetSystemTime();
	for (i = 0; i < RN_SLOTS; i++)
		if (rnTab[i].used && !rnExpired(&rnTab[i], now) && !memcmp(rnTab[i].n, n, 16)) { slot = i; break; }
	if (slot < 0)                                                         why = "nonce";
	else if (rnBusy)                                                      why = "busy";
	else if (rnVerified && (systime_t)(now - rnLastVerify) < RN_VERIFY_GAP_MS) why = "rate";
	else { rnBusy = 1; rnVerified = 1; rnLastVerify = now; rnStir(sig, sizeof(sig)); }
	osReleaseMutex(&rnMutex);
	if (why) { rnLogFail(why); return remoteRedirect(c, NULL); }

	/* 3) 서명 검증 — 서명 대상의 nonce는 소문자 hex로 재구성. 검증 동안만 LLOW + 양보 */
	rnToHex(n, 16, nonceHx);
	snprintf(msg, sizeof(msg), "sv-remote/v1|%s|%s", acct, nonceHx);
	rnHexBytes(REMOTE_PK_HEX, pk, 32);
	c0 = RN_CYCCNT;
	os_tsk_prio_self(OS_TASK_PRIORITY_LLOW);
	rnYield = 1;
	e = ed25519VerifySignature(pk, msg, strlen(msg), NULL, 0, 0, sig);
	rnYield = 0;
	os_tsk_prio_self(OS_TASK_PRIORITY_LOW);
	cyc = RN_CYCCNT - c0;

	/* 4) 성공 시에만 nonce 폐기(검증 중 발급 폭주로 이미 밀려났으면 그대로 소멸) */
	osAcquireMutex(&rnMutex);
	if (e == NO_ERROR)
		for (i = 0; i < RN_SLOTS; i++)
			if (rnTab[i].used && !memcmp(rnTab[i].n, n, 16)) rnTab[i].used = 0;
	rnBusy = 0;
	osReleaseMutex(&rnMutex);

	printf("[REMOTE] link %s acct=%s (%u ms)\n", e == NO_ERROR ? "OK" : "bad signature",
		acct, (unsigned)(cyc / 204000u));		/* 코어 204MHz(RTX OS_CLOCK) */
	rlogAdd(c, role, e == NO_ERROR, cyc / 204000u);
	if (e != NO_ERROR) return remoteRedirect(c, NULL);

	webMakeToken(role, tok);
	return remoteRedirect(c, tok);
}

/*============================ Dashboard 데이터 ==============================*/

/*============================ Dashboard 데이터 ==============================*/
static float favg3(const float *a) { return (a[0] + a[1] + a[2]) / 3.0f; }

static int webNch(void);
static int qparam(const char *qs, const char *key);

/* GET /api/dashboard?ch=N — CHn 순시치(기본 CH1, 범위 밖이면 CH1). IOM 은 CH1 고정 */
static error_t apiDashboard(HttpConnection *c)
{
	char b[192];   /* 작은 버퍼로 분할 기록(태스크 스택 절약) */
	int ch = qparam(c->request.queryString, "ch");
	METERING *m;

	if (ch < 1 || ch > webNch()) ch = 1;
	m = &meter[ch - 1].meter;

	if (beginJson(c)) return ERROR_WRITE_FAILED;
	snprintf(b, sizeof(b),
		"{\"ok\":true,\"data\":{\"ch\":%d,\"freq\":%.2f,\"v_avg\":%.1f,\"i_avg\":%.2f,"
		"\"u\":[%.1f,%.1f,%.1f],\"i\":[%.2f,%.2f,%.2f],",
		ch, m->Freq, m->U[3], m->I[3],
		m->U[0], m->U[1], m->U[2], m->I[0], m->I[1], m->I[2]);
	w(c, b);
	snprintf(b, sizeof(b),
		"\"p\":%.2f,\"q\":%.2f,\"s\":%.2f,\"pf\":%.2f,"
		"\"u_unbal\":%.1f,\"i_unbal\":%.1f,"
		"\"thd_u\":%.1f,\"thd_i\":%.1f,\"tdd_i\":%.1f,",
		m->P[3] / 1000.0f, m->Q[3] / 1000.0f, m->S[3] / 1000.0f,
		(float)fabs(m->PF[3]),	/* PF는 이미 %(fabs(P/S*100)) — 중복 ×100 제거(9977→99.77) */
		m->Ubal[0], m->Ibal[0],
		favg3(m->THD_U), favg3(m->THD_I), favg3(m->TDD_I));
	w(c, b);
	{
		ENERGY_REG64 *E = &meter[ch - 1].egy.Ereg64;   /* TOTAL,KWH,IMPORT/EXPORT 누적(Wh→kWh) */
		snprintf(b, sizeof(b), "\"imp_kwh\":%.2f,\"exp_kwh\":%.2f,",
			(double)E->cell[0][0][0] / 1000.0, (double)E->cell[0][0][1] / 1000.0);
		w(c, b);
	}
	{
		IOM_DATA *io = &meter[0].iom;   /* IOM DATA 7050~7069: DI status/pulse/TEMP */
		IO_CFG   *cf = &meter[0].setting.iom;   /* dt=diType(0=DI,1=PI), db=debounce, sc=piConst */
		snprintf(b, sizeof(b),
			"\"iom\":{\"di\":[%u,%u,%u,%u],\"pi\":[%u,%u,%u,%u],\"temp\":[%.1f,%.1f,%.1f,%.1f],",
			(unsigned)io->diStatus[0], (unsigned)io->diStatus[1], (unsigned)io->diStatus[2], (unsigned)io->diStatus[3],
			(unsigned)io->piData[0], (unsigned)io->piData[1], (unsigned)io->piData[2], (unsigned)io->piData[3],
			io->aiData[0], io->aiData[1], io->aiData[2], io->aiData[3]);
		w(c, b);
		snprintf(b, sizeof(b),
			"\"dt\":[%u,%u,%u,%u],\"db\":[%u,%u,%u,%u],\"sc\":[%u,%u,%u,%u]}}}",
			(unsigned)cf->diType[0], (unsigned)cf->diType[1], (unsigned)cf->diType[2], (unsigned)cf->diType[3],
			(unsigned)cf->debounce[0], (unsigned)cf->debounce[1], (unsigned)cf->debounce[2], (unsigned)cf->debounce[3],
			(unsigned)cf->piConst[0], (unsigned)cf->piConst[1], (unsigned)cf->piConst[2], (unsigned)cf->piConst[3]);
		w(c, b);
	}
	return httpCloseStream(c);
}

/* HWMODEL 채널 수(측정 루프 바운드) — getHwCh(2/3)를 배열 크기(METER_CH_COUNT)로 캡 */
static int webNch(void) { int n = getHwCh(); return (n > METER_CH_COUNT) ? METER_CH_COUNT : n; }

/* GET /api/feeders — 논리 피더(buildFeederMap, 최대 MAX_CH)별 계측 + 전력·에너지
 *  3상 피더: 미터 통째. 단상 피더: CT 슬롯(slot) 값을 wiring 상(vphase) 자리에 넣고 나머지 상은 0
 *  (Simple 맵 smpFill1ph 와 동일 규칙, Ig/Upp/불평형은 단상에서 0).
 *  [26/11/19] Feeder 상태 칸(SV900 Channel Status 형식)용으로 MAX_CH 개 전부 출력:
 *   미등록(NOT_USED·칩 부족)은 {n,wiring,reg:0} 만. 등록 피더는 reg:1 + cb(=Simple 50021 cbStatus 규칙:
 *   평균 상전류 >= 시동전류) + 배정(ch=칩 1~, ct=CT슬롯 1~, vph=단상 전압상 0~2 / 3상 -1) + 에너지. */
static error_t apiFeeders(HttpConnection *c)
{
	char b[256];
	FEEDER_MAP map[MAX_CH];
	int f, k, first = 1;

	buildFeederMap(map);
	if (beginJson(c)) return ERROR_WRITE_FAILED;
	w(c, "{\"ok\":true,\"feeders\":[");
	for (f = 0; f < MAX_CH; f++) {
		METERING *m;
		ENERGY_REG64 *e64;
		int id = map[f].meter, s = map[f].slot, g;	/* g: 에너지 그룹(0=Total, 1+slot=상) */
		float u[3] = {0}, upp[3] = {0}, cur[3] = {0}, thdu[3] = {0}, thdi[3] = {0}, tddi[3] = {0};
		float uang[3] = {0}, iang[3] = {0};	/* 벡터도 각도(°) — Simple 맵 Uangle/Iangle 과 동일 규칙 */
		float ig = 0, pf, p, q, sv, uunb = 0, iunb = 0, iavg;

		if (!map[f].valid || id >= webNch()) {		/* NOT_USED·미배정 피더 → 상태 칸 Unregistered */
			snprintf(b, sizeof(b), "%s{\"n\":%d,\"wiring\":%u,\"reg\":0}",
				first ? "" : ",", f + 1, (unsigned)pdb->pt[f].wiring);
			w(c, b);
			first = 0;
			continue;
		}
		m = &meter[id].meter;

		if (map[f].is3ph) {
			for (k = 0; k < 3; k++) {
				u[k] = m->U[k]; upp[k] = m->Upp[k]; cur[k] = m->I[k];
				thdu[k] = m->THD_U[k]; thdi[k] = m->THD_I[k]; tddi[k] = m->TDD_I[k];
				uang[k] = m->Uangle[k]; iang[k] = m->Iangle[k];
			}
			ig = m->Ig;	/* 맵 261110: 피더 In→Ig */
			pf = m->PF[3]; p = m->P[3]; q = m->Q[3]; sv = m->S[3];
			uunb = m->Ubal[0]; iunb = m->Ibal[0];
			iavg = m->I[3];
			g = 0;
		} else {
			k = map[f].vphase;	/* redirect로 U[slot]가 해당 상 전압 */
			u[k] = m->U[s]; cur[k] = m->I[s];
			thdu[k] = m->THD_U[s]; thdi[k] = m->THD_I[s]; tddi[k] = m->TDD_I[s];
			uang[k] = m->Uangle[s]; iang[k] = m->Iangle[s];	/* = modbus.c smpFill1ph */
			pf = m->PF[s]; p = m->P[s]; q = m->Q[s]; sv = m->S[s];
			iavg = m->I[s];
			g = 1 + s;
		}
		e64 = &meter[id].egy.Ereg64;

		snprintf(b, sizeof(b),
			"%s{\"n\":%d,\"wiring\":%u,\"reg\":1,\"cb\":%u,\"ch\":%d,\"ct\":%d,\"vph\":%d,\"freq\":%.2f,"
			"\"u\":[%.1f,%.1f,%.1f],\"upp\":[%.1f,%.1f,%.1f],",
			first ? "" : ",", f + 1, (unsigned)pdb->pt[f].wiring,
			(unsigned)((iavg >= meter[id].cntl.I_start) ? 1 : 0),	/* = modbus.c copySimpleMap cbStatus */
			id + 1, map[f].is3ph ? 0 : s + 1, (int)map[f].vphase, m->Freq,
			u[0], u[1], u[2], upp[0], upp[1], upp[2]);
		w(c, b);
		snprintf(b, sizeof(b), "\"i\":[%.2f,%.2f,%.2f],\"ig\":%.2f,"
			"\"uang\":[%.1f,%.1f,%.1f],\"iang\":[%.1f,%.1f,%.1f],",
			cur[0], cur[1], cur[2], ig,
			uang[0], uang[1], uang[2], iang[0], iang[1], iang[2]);
		w(c, b);
		/* 누적 에너지(Ereg64, Wh→kWh) — 화면이 Total(I+E)·Net(I−E)를 계산 */
		snprintf(b, sizeof(b),
			"\"kwh\":%.2f,\"kwh_e\":%.2f,\"kvarh_i\":%.2f,\"kvarh_e\":%.2f,\"kvah\":%.2f,",
			(double)e64->cell[g][EGY_MODE_KWH][EGY_SIGN_IMPORT] / 1000.0,
			(double)e64->cell[g][EGY_MODE_KWH][EGY_SIGN_EXPORT] / 1000.0,
			(double)e64->cell[g][EGY_MODE_KVARH][EGY_SIGN_IMPORT] / 1000.0,
			(double)e64->cell[g][EGY_MODE_KVARH][EGY_SIGN_EXPORT] / 1000.0,
			(double)e64->cell[g][EGY_MODE_KVAH][EGY_SIGN_IMPORT] / 1000.0);
		w(c, b);
		snprintf(b, sizeof(b),
			"\"thdu\":[%.1f,%.1f,%.1f],\"thdi\":[%.1f,%.1f,%.1f],\"tddi\":[%.1f,%.1f,%.1f],"
			"\"pf\":%.3f,\"p\":%.3f,\"q\":%.3f,\"s\":%.3f,\"uunb\":%.1f,\"iunb\":%.1f,\"st\":%u}",
			thdu[0], thdu[1], thdu[2], thdi[0], thdi[1], thdi[2],
			tddi[0], tddi[1], tddi[2],
			pf, p / 1000.0f, q / 1000.0f, sv / 1000.0f,
			uunb, iunb, (unsigned)(m->meterStatus ? 1 : 0));
		w(c, b);
		first = 0;
	}
	w(c, "]}");
	return httpCloseStream(c);
}

/* GET /api/channels — 채널별 전체 계측(Meter) + 위상각(Phase) */
static error_t apiChannels(HttpConnection *c)
{
	char b[256];
	int i;

	if (beginJson(c)) return ERROR_WRITE_FAILED;
	w(c, "{\"ok\":true,\"ch\":[");
	for (i = 0; i < webNch(); i++) {
		METERING *m = &meter[i].meter;
		CNTL_DATA *cn = &meter[i].cntl;
		snprintf(b, sizeof(b),
			"%s{\"n\":%d,\"wiring\":%u,\"st\":%u,\"freq\":%.2f,\"temp\":%.1f,"
			"\"u\":[%.1f,%.1f,%.1f,%.1f],\"upp\":[%.1f,%.1f,%.1f,%.1f],",
			i ? "," : "", i + 1, (unsigned)meter[0].setting.pt[i].wiring,
			(unsigned)(m->meterStatus ? 1 : 0), m->Freq, m->Temp,
			m->U[0], m->U[1], m->U[2], m->U[3], m->Upp[0], m->Upp[1], m->Upp[2], m->Upp[3]);
		w(c, b);
		snprintf(b, sizeof(b),
			"\"uu\":%.2f,\"uo\":%.2f,\"uzs\":[%.2f,%.1f],\"ups\":[%.2f,%.1f],\"uns\":[%.2f,%.1f],"
			"\"uang\":[%.1f,%.1f,%.1f],",
			m->Ubal[0], m->Ubal[1], m->Uzs[0], m->Uzs[1], m->Ups[0], m->Ups[1], m->Uns[0], m->Uns[1],
			m->Uangle[0], m->Uangle[1], m->Uangle[2]);
		w(c, b);
		snprintf(b, sizeof(b),
			"\"uundev\":[%.1f,%.1f,%.1f],\"uovdev\":[%.1f,%.1f,%.1f],"
			"\"i\":[%.2f,%.2f,%.2f,%.2f],\"itot\":%.2f,\"in\":%.2f,\"isum\":%.2f,\"ig\":%.2f,",
			m->UUndev[0], m->UUndev[1], m->UUndev[2], m->UOvdev[0], m->UOvdev[1], m->UOvdev[2],
			m->I[0], m->I[1], m->I[2], m->I[3], m->Itot, m->In, m->Isum, m->Ig);
		w(c, b);
		snprintf(b, sizeof(b),
			"\"izs\":[%.2f,%.1f],\"ips\":[%.2f,%.1f],\"ins\":[%.2f,%.1f],"
			"\"iang\":[%.1f,%.1f,%.1f],\"iu\":%.2f,\"io\":%.2f,",
			m->Izs[0], m->Izs[1], m->Ips[0], m->Ips[1], m->Ins[0], m->Ins[1],
			m->Iangle[0], m->Iangle[1], m->Iangle[2], m->Ibal[0], m->Ibal[1]);
		w(c, b);
		snprintf(b, sizeof(b),
			"\"p\":[%.2f,%.2f,%.2f,%.2f],\"q\":[%.2f,%.2f,%.2f,%.2f],\"s\":[%.2f,%.2f,%.2f,%.2f],",
			m->P[0]/1000.0f, m->P[1]/1000.0f, m->P[2]/1000.0f, m->P[3]/1000.0f,
			m->Q[0]/1000.0f, m->Q[1]/1000.0f, m->Q[2]/1000.0f, m->Q[3]/1000.0f,
			m->S[0]/1000.0f, m->S[1]/1000.0f, m->S[2]/1000.0f, m->S[3]/1000.0f);
		w(c, b);
		snprintf(b, sizeof(b),
			"\"fp\":[%.2f,%.2f,%.2f,%.2f],\"fq\":[%.2f,%.2f,%.2f,%.2f],\"fs\":[%.2f,%.2f,%.2f,%.2f],",
			m->fP[0]/1000.0f, m->fP[1]/1000.0f, m->fP[2]/1000.0f, m->fP[3]/1000.0f,
			m->fQ[0]/1000.0f, m->fQ[1]/1000.0f, m->fQ[2]/1000.0f, m->fQ[3]/1000.0f,
			m->fS[0]/1000.0f, m->fS[1]/1000.0f, m->fS[2]/1000.0f, m->fS[3]/1000.0f);
		w(c, b);
		snprintf(b, sizeof(b),
			"\"pf\":[%.3f,%.3f,%.3f,%.3f],\"dpf\":[%.3f,%.3f,%.3f,%.3f],"
			"\"d\":[%.2f,%.2f,%.2f,%.2f],\"pang\":[%.1f,%.1f,%.1f,%.1f],",
			m->PF[0], m->PF[1], m->PF[2], m->PF[3], m->dPF[0], m->dPF[1], m->dPF[2], m->dPF[3],
			m->D[0]/1000.0f, m->D[1]/1000.0f, m->D[2]/1000.0f, m->D[3]/1000.0f,
			m->Pangle[0], m->Pangle[1], m->Pangle[2], m->Pangle[3]);
		w(c, b);
		snprintf(b, sizeof(b),
			"\"thdu\":[%.2f,%.2f,%.2f],\"thdupp\":[%.2f,%.2f,%.2f],"
			"\"cfu\":[%.2f,%.2f,%.2f],\"cfupp\":[%.2f,%.2f,%.2f],",
			m->THD_U[0], m->THD_U[1], m->THD_U[2], m->THD_Upp[0], m->THD_Upp[1], m->THD_Upp[2],
			m->CF_U[0], m->CF_U[1], m->CF_U[2], m->CF_Upp[0], m->CF_Upp[1], m->CF_Upp[2]);
		w(c, b);
		snprintf(b, sizeof(b),
			"\"thdi\":[%.2f,%.2f,%.2f],\"tddi\":[%.2f,%.2f,%.2f],"
			"\"kfi\":[%.2f,%.2f,%.2f],\"cfi\":[%.2f,%.2f,%.2f],",
			m->THD_I[0], m->THD_I[1], m->THD_I[2], m->TDD_I[0], m->TDD_I[1], m->TDD_I[2],
			m->KF_I[0], m->KF_I[1], m->KF_I[2], m->CF_I[0], m->CF_I[1], m->CF_I[2]);
		w(c, b);
		snprintf(b, sizeof(b),
			"\"fu\":[%.1f,%.1f,%.1f,%.1f],\"fi\":[%.2f,%.2f,%.2f,%.2f],"
			"\"uiang\":[%.1f,%.1f,%.1f]}",
			m->fU[0], m->fU[1], m->fU[2], m->fU[3], m->fI[0], m->fI[1], m->fI[2], m->fI[3],
			cn->UIangle[0], cn->UIangle[1], cn->UIangle[2]);
		w(c, b);
	}
	w(c, "]}");
	return httpCloseStream(c);
}

/* GET /api/minmax — 채널별 Max/Min(+타임스탬프) */
static void mmEmit(HttpConnection *c, const char *nm, MAXMIN_DATA *d, int first)
{
	char b[128];
	snprintf(b, sizeof(b), "%s{\"nm\":\"%s\",\"mx\":%.2f,\"mxt\":%u,\"mn\":%.2f,\"mnt\":%u}",
		first ? "" : ",", nm, d->max, (unsigned)d->max_ts, d->min, (unsigned)d->min_ts);
	w(c, b);
}

static error_t apiMinmax(HttpConnection *c)
{
	char b[64];
	int i;

	if (beginJson(c)) return ERROR_WRITE_FAILED;
	w(c, "{\"ok\":true,\"ch\":[");
	for (i = 0; i < webNch(); i++) {
		MAXMIN *mm = &meter[i].maxmin;
		snprintf(b, sizeof(b), "%s{\"n\":%d,\"reset_ts\":%u,\"m\":[",
			i ? "," : "", i + 1, (unsigned)mm->rstTime);
		w(c, b);
		mmEmit(c, "Frequency", &mm->Freq, 1);  mmEmit(c, "Temp", &mm->Temp, 0);
		mmEmit(c, "U1", &mm->U[0], 0); mmEmit(c, "U2", &mm->U[1], 0); mmEmit(c, "U3", &mm->U[2], 0); mmEmit(c, "U~", &mm->U[3], 0);
		mmEmit(c, "U12", &mm->Upp[0], 0); mmEmit(c, "U23", &mm->Upp[1], 0); mmEmit(c, "U31", &mm->Upp[2], 0); mmEmit(c, "Upp~", &mm->Upp[3], 0);
		mmEmit(c, "I1", &mm->I[0], 0); mmEmit(c, "I2", &mm->I[1], 0); mmEmit(c, "I3", &mm->I[2], 0); mmEmit(c, "I~", &mm->I[3], 0);
		mmEmit(c, "I total", &mm->Itot, 0); mmEmit(c, "In", &mm->In, 0); mmEmit(c, "Isum", &mm->Isum, 0);
		mmEmit(c, "P1", &mm->P[0], 0); mmEmit(c, "P2", &mm->P[1], 0); mmEmit(c, "P3", &mm->P[2], 0); mmEmit(c, "P total", &mm->P[3], 0);
		mmEmit(c, "Q1", &mm->Q[0], 0); mmEmit(c, "Q2", &mm->Q[1], 0); mmEmit(c, "Q3", &mm->Q[2], 0); mmEmit(c, "Q total", &mm->Q[3], 0);
		mmEmit(c, "S1", &mm->S[0], 0); mmEmit(c, "S2", &mm->S[1], 0); mmEmit(c, "S3", &mm->S[2], 0); mmEmit(c, "S total", &mm->S[3], 0);
		mmEmit(c, "PF L1", &mm->PF[0], 0); mmEmit(c, "PF L2", &mm->PF[1], 0); mmEmit(c, "PF L3", &mm->PF[2], 0); mmEmit(c, "PF total", &mm->PF[3], 0);
		mmEmit(c, "THD U1", &mm->THD_U[0], 0); mmEmit(c, "THD U2", &mm->THD_U[1], 0); mmEmit(c, "THD U3", &mm->THD_U[2], 0);
		mmEmit(c, "THD U12", &mm->THD_Upp[0], 0); mmEmit(c, "THD U23", &mm->THD_Upp[1], 0); mmEmit(c, "THD U31", &mm->THD_Upp[2], 0);
		mmEmit(c, "THD I1", &mm->THD_I[0], 0); mmEmit(c, "THD I2", &mm->THD_I[1], 0); mmEmit(c, "THD I3", &mm->THD_I[2], 0);
		w(c, "]}");
	}
	w(c, "]}");
	return httpCloseStream(c);
}

/* 2워드(리틀워드) → float 재해석 */
static float w2f(uint16_t lo, uint16_t hi)
{
	union { uint32_t u; float f; } x;
	x.u = (uint32_t)lo | ((uint32_t)hi << 16);
	return x.f;
}

/* GET /api/energynow — 현재/당월/전월 × Total/L1~3 × 5종 에너지 매트릭스(0.1kWh) */
static const char *E_PNAME[3] = { "Current", "This Month", "Last Month" };
static const char *E_GNAME[4] = { "Total", "L1", "L2", "L3" };

static error_t apiEnergyNow(HttpConnection *c)
{
	char b[224];
	int i, pi, gi;

	if (beginJson(c)) return ERROR_WRITE_FAILED;
	w(c, "{\"ok\":true,\"ch\":[");
	for (i = 0; i < webNch(); i++) {
		ENERGY *e = &meter[i].egy;
		snprintf(b, sizeof(b), "%s{\"n\":%d,\"periods\":[", i ? "," : "", i + 1);
		w(c, b);
		for (pi = 0; pi < 3; pi++) {
			ENERGY_REG32 *R = &e->Ereg32[pi];
			snprintf(b, sizeof(b), "%s{\"name\":\"%s\",\"groups\":[", pi ? "," : "", E_PNAME[pi]);
			w(c, b);
			for (gi = 0; gi < 4; gi++) {
				snprintf(b, sizeof(b),
					"%s{\"name\":\"%s\",\"import_kwh\":%.1f,\"export_kwh\":%.1f,"
					"\"import_kvarh\":%.1f,\"export_kvarh\":%.1f,\"kvah\":%.1f}",
					gi ? "," : "", E_GNAME[gi],
					R->cell[gi][0][0] * 0.1, R->cell[gi][0][1] * 0.1,
					R->cell[gi][1][0] * 0.1, R->cell[gi][1][1] * 0.1,
					R->cell[gi][2][0] * 0.1);
				w(c, b);
			}
			w(c, "]}");
		}
		w(c, "]}");
	}
	w(c, "]}");
	return httpCloseStream(c);
}

/* GET /api/energylog — 채널별 시간별(24h) 당일/전일 kWh (elog 블록) */
static error_t apiEnergyLog(HttpConnection *c)
{
	char b[64];
	int i, k;

	if (beginJson(c)) return ERROR_WRITE_FAILED;
	w(c, "{\"ok\":true,\"ch\":[");
	for (i = 0; i < webNch(); i++) {
		uint16_t *E = (uint16_t *)&meter[i].elog[0];   /* elog[0]=전일, elog[1]=당일 */
		uint32_t lts = (uint32_t)E[0]   | ((uint32_t)E[1]   << 16);
		uint32_t tts = (uint32_t)E[200] | ((uint32_t)E[201] << 16);
		double lt = 0, tt = 0;

		snprintf(b, sizeof(b), "%s{\"n\":%d,\"last_ts\":%u,\"this_ts\":%u,\"last\":[",
			i ? "," : "", i + 1, (unsigned)lts, (unsigned)tts);
		w(c, b);
		for (k = 0; k < 24; k++) { float v = w2f(E[2 + 8 * k], E[3 + 8 * k]); lt += v; snprintf(b, sizeof(b), "%s%.2f", k ? "," : "", v); w(c, b); }
		w(c, "],\"this\":[");
		for (k = 0; k < 24; k++) { float v = w2f(E[202 + 8 * k], E[203 + 8 * k]); tt += v; snprintf(b, sizeof(b), "%s%.2f", k ? "," : "", v); w(c, b); }
		snprintf(b, sizeof(b), "],\"last_total\":%.1f,\"this_total\":%.1f}", lt, tt);
		w(c, b);
	}
	w(c, "]}");
	return httpCloseStream(c);
}

/* GET /api/energy.csv — 채널별 시간별(24h) 당일/전일 kWh CSV 다운로드 */
static error_t apiEnergyCsv(HttpConnection *c)
{
	char b[96];
	int i, k, nch = webNch();

	if (beginCsv(c)) return ERROR_WRITE_FAILED;
	w(c, "hour");
	for (i = 0; i < nch; i++) { snprintf(b, sizeof(b), ",CH%d_today_kWh,CH%d_last_kWh", i + 1, i + 1); w(c, b); }
	w(c, "\r\n");
	for (k = 0; k < 24; k++) {
		snprintf(b, sizeof(b), "%02d", k);
		w(c, b);
		for (i = 0; i < nch; i++) {
			uint16_t *E = (uint16_t *)&meter[i].elog[0];   /* E[2+8k]=전일, E[202+8k]=당일 시간별 kWh */
			snprintf(b, sizeof(b), ",%.2f,%.2f",
				w2f(E[202 + 8 * k], E[203 + 8 * k]), w2f(E[2 + 8 * k], E[3 + 8 * k]));
			w(c, b);
		}
		w(c, "\r\n");
	}
	return httpCloseStream(c);
}

/* GET /api/demandlog — 채널별 96점(15분) P 수요 프로파일(kW) */
static error_t apiDemandLog(HttpConnection *c)
{
	char b[64];
	int i, k;

	if (beginJson(c)) return ERROR_WRITE_FAILED;
	w(c, "{\"ok\":true,\"ch\":[");
	for (i = 0; i < webNch(); i++) {
		DEMAND *d = &meter[i].dm;
		double sum = 0, pk = 0;
		int pki = 0;
		snprintf(b, sizeof(b), "%s{\"n\":%d,\"ts\":%u,\"vals\":[",
			i ? "," : "", i + 1, (unsigned)d->dmdLogTs);
		w(c, b);
		for (k = 0; k < 96; k++) {
			float v = d->DP_P_Log[k] / 1000.0f;
			if (v > pk) { pk = v; pki = k; }
			sum += v;
			snprintf(b, sizeof(b), "%s%.2f", k ? "," : "", v);
			w(c, b);
		}
		snprintf(b, sizeof(b), "],\"peak\":%.2f,\"peaki\":%d,\"avg\":%.2f}", pk, pki, sum / 96.0);
		w(c, b);
	}
	w(c, "]}");
	return httpCloseStream(c);
}

/* GET /api/demand.csv — 수요 프로파일(96×15분, 채널별 kW) CSV 다운로드 */
static error_t apiDemandCsv(HttpConnection *c)
{
	char b[96];
	int i, k, nch = webNch();

	if (beginCsv(c)) return ERROR_WRITE_FAILED;
	w(c, "slot");
	for (i = 0; i < nch; i++) { snprintf(b, sizeof(b), ",CH%d_kW", i + 1); w(c, b); }
	w(c, "\r\n");
	for (k = 0; k < 96; k++) {
		snprintf(b, sizeof(b), "%02d:%02d", (k * 15) / 60, (k * 15) % 60);
		w(c, b);
		for (i = 0; i < nch; i++) {
			snprintf(b, sizeof(b), ",%.2f", meter[i].dm.DP_P_Log[k] / 1000.0f);
			w(c, b);
		}
		w(c, "\r\n");
	}
	return httpCloseStream(c);
}

/* GET /api/harmonics?opt=pv|lv|cur — 채널별 고조파(차수 2~63, %=raw/10) */
static error_t apiHarmonics(HttpConnection *c)
{
	char b[48];
	int i, ph, o, sel = 0;   /* 0=상전압(U), 1=선간(Upp), 2=전류(I) */
	const char *q = c->request.queryString;

	if (q) { if (strstr(q, "opt=lv")) sel = 1; else if (strstr(q, "opt=cur")) sel = 2; }

	if (beginJson(c)) return ERROR_WRITE_FAILED;
	snprintf(b, sizeof(b), "{\"ok\":true,\"opt\":%d,\"orders\":[", sel);
	w(c, b);
	for (o = 2; o <= 63; o++) { snprintf(b, sizeof(b), "%s%d", o > 2 ? "," : "", o); w(c, b); }
	w(c, "],\"ch\":[");
	for (i = 0; i < webNch(); i++) {
		HARMONICS *hd = &meter[i].hd;
		uint16_t (*arr)[64] = (sel == 1) ? hd->Upp : (sel == 2) ? hd->I : hd->U;
		snprintf(b, sizeof(b), "%s{\"n\":%d,\"ph\":[", i ? "," : "", i + 1);
		w(c, b);
		for (ph = 0; ph < 3; ph++) {
			w(c, ph ? ",[" : "[");
			for (o = 2; o <= 63; o++) { snprintf(b, sizeof(b), "%s%.2f", o > 2 ? "," : "", arr[ph][o] / 100.0f); w(c, b); }	/* hd=비율×10000=%×100 → /100=% (기존 /10은 10×오류). [26/11/20] 0.01% 분해능 그대로 %.2f */
			w(c, "]");
		}
		w(c, "]}");
	}
	w(c, "]}");
	return httpCloseStream(c);
}

/* GET /api/waveform[?ch=N] — 채널별 V/I 파형(상별 160샘플). wv는 read-trigger라 갱신 후 직렬화 */
static error_t apiWaveform(HttpConnection *c)
{
	char b[48];
	int i, ph, k, first = 1;
	int only = qparam(c->request.queryString, "ch");	/* [26/11/20] ?ch=N 이면 그 채널만(캡처·JSON 1/3) */

	if (only < 1 || only > webNch()) only = 0;
	if (beginJson(c)) return ERROR_WRITE_FAILED;
	w(c, "{\"ok\":true,\"channels\":[");
	for (i = 0; i < webNch(); i++) {
		WAVEFORM_L16 *wv;
		float vs, is;
		if (only && i != only - 1) continue;
		copyModbusWaveData(i);   /* 최신 파형 캡처(Modbus 읽기 경로와 동일) */
		wv = &meter[i].wv;
		vs = wv->vscale ? wv->vscale : 1.0f;
		is = wv->iscale ? wv->iscale : 1.0f;
		snprintf(b, sizeof(b), "%s{\"n\":%d,\"v\":[", first ? "" : ",", i + 1);
		first = 0;
		w(c, b);
		for (ph = 0; ph < 3; ph++) {
			w(c, ph ? ",[" : "[");
			for (k = 0; k < 160; k++) { snprintf(b, sizeof(b), "%s%.1f", k ? "," : "", wv->U[ph][k] * vs); w(c, b); }
			w(c, "]");
		}
		w(c, "],\"i\":[");
		for (ph = 0; ph < 3; ph++) {
			w(c, ph ? ",[" : "[");
			for (k = 0; k < 160; k++) { snprintf(b, sizeof(b), "%s%.2f", k ? "," : "", wv->I[ph][k] * is); w(c, b); }
			w(c, "]");
		}
		w(c, "]}");
	}
	w(c, "]}");
	return httpCloseStream(c);
}

/* GET /api/en50160[?wk=1] — 채널별 EN50160 준수(rpt[0]=금주, [26/11/20] wk=1 → rpt[1]=전주: 부팅·주 바뀔 때 전주 qw 파일에서 채움).
 *  값=compliance%(=raw/100), p=준수여부 */
static void enEmit(HttpConnection *c, int first, int pass, float v0, float v1, float v2, int nvals)
{
	char b[96], s[48];
	if (nvals == 1) snprintf(s, sizeof(s), "%.2f,null,null", v0);
	else            snprintf(s, sizeof(s), "%.2f,%.2f,%.2f", v0, v1, v2);
	snprintf(b, sizeof(b), "%s{\"v\":[%s],\"p\":%d}", first ? "" : ",", s, pass);
	w(c, b);
}

/* [26/11/19] 알람/이벤트 이력은 RAM 링버퍼(alarmFifo/eventFifo, 채널당 1024건)에서 최신순으로 직접 읽는다.
 *  Modbus 페이지 창(alist/elist/itic·itic2, 명령 7836~7853)의 커서를 웹이 움직이지 않으므로 상위 시스템 폴링과 충돌 없음.
 *  fr·count 는 시작 시 한 번만 읽는다 — 기록 도중이면 경계 1건이 어긋날 수 있고 다음 폴링에서 바로잡힌다. */
#define IS_ITIC_EVT(t)	((t) >= E_SAG && (t) <= E_RVC)	/* 전압 ITIC 대상(alarm.c iticTypeMatches 와 동일) */

static void fifoSnap(int fr, int cnt, int cap, int *pfr, int *pcnt)
{
	if (cnt > cap) cnt = cap;
	if (cnt < 0) cnt = 0;
	if (fr >= cap) fr = 0;
	*pfr = fr; *pcnt = cnt;
}

/* 최신순 k번째(0=최신) 슬롯 — fr=다음 기록 위치 */
static int ringNewest(int fr, int k, int cap)
{
	int ix = fr - 1 - k;
	while (ix < 0) ix += cap;
	return ix;
}

/* 이벤트 1건 JSON. level=3상 최대, chn>0 이면 채널번호 포함, withPct 면 ITIC 크기% 포함 */
static void evRowEmit(HttpConnection *c, const ITIC_LOG *e, int first, int chn, int withPct)
{
	char b[192];
	int p, ph, useMin;
	float lv = e->level[0], mag, pct;

	if (e->level[1] > lv) lv = e->level[1];
	if (e->level[2] > lv) lv = e->level[2];
	p = snprintf(b, sizeof(b), "%s{", first ? "" : ",");
	if (chn) p += snprintf(b + p, sizeof(b) - p, "\"chn\":%d,", chn);
	p += snprintf(b + p, sizeof(b) - p, "\"type\":%u,\"ts\":%u,\"dur\":%u,\"mask\":%u,\"level\":%.2f",
		(unsigned)e->type, (unsigned)e->startTs, (unsigned)e->duration, (unsigned)e->mask, lv);
	if (withPct) {
		/* ITIC 크기%: sag/intr=잔류(min), 그 외(swell/oc/rvc)=peak(max), mask 참여 상만.
		 * Y축(공칭 %)에 찍기 위해 정격(norm=PT1/CT1)으로 정규화 (norm=0이면 raw) */
		useMin = (e->type == E_SAG || e->type == E_sINTR || e->type == E_lINTR);
		mag = -1.0f;
		for (ph = 0; ph < 3; ph++) {
			if (e->mask && !(e->mask & (1 << ph))) continue;
			if (mag < 0.0f) mag = e->level[ph];
			else if (useMin) { if (e->level[ph] < mag) mag = e->level[ph]; }
			else if (e->level[ph] > mag) mag = e->level[ph];
		}
		if (mag < 0.0f) mag = lv;
		pct = (e->norm > 0.0f) ? (mag / e->norm * 100.0f) : mag;
		p += snprintf(b + p, sizeof(b) - p, ",\"pct\":%.1f", pct);
	}
	snprintf(b + p, sizeof(b) - p, "}");
	w(c, b);
}

static error_t apiEn50160(HttpConnection *c)
{
	char b[128];
	int i;
	int wk = (qparam(c->request.queryString, "wk") == 1) ? 1 : 0;	/* 0=This Week, 1=Last Week */

	if (beginJson(c)) return ERROR_WRITE_FAILED;
	snprintf(b, sizeof(b), "{\"ok\":true,\"wk\":%d,\"ch\":[", wk);
	w(c, b);
	for (i = 0; i < webNch(); i++) {
		EN50160 *r = &meter[i].rpt[wk];
		uint32_t cm = r->compliance;
#define ENP(ri) (((cm >> (ri)) & 1u) ? 0 : 1)   /* 비트 set = FAIL */
		snprintf(b, sizeof(b), "%s{\"n\":%d,\"start\":%u,\"end\":%u,\"rows\":[",
			i ? "," : "", i + 1, (unsigned)r->sTime, (unsigned)r->eTime);
		w(c, b);
		enEmit(c, 1, ENP(0), r->Fvar1 / 100.0f, 0, 0, 1);
		enEmit(c, 0, ENP(1), r->Fvar2 / 100.0f, 0, 0, 1);
		enEmit(c, 0, ENP(2), r->Volt1[0] / 100.0f, r->Volt1[1] / 100.0f, r->Volt1[2] / 100.0f, 3);
		enEmit(c, 0, ENP(3), r->Volt2[0] / 100.0f, r->Volt2[1] / 100.0f, r->Volt2[2] / 100.0f, 3);
		enEmit(c, 0, ENP(4), r->Voltbal / 100.0f, 0, 0, 1);
		enEmit(c, 0, ENP(5), r->VoltThd[0] / 100.0f, r->VoltThd[1] / 100.0f, r->VoltThd[2] / 100.0f, 3);
		enEmit(c, 0, ENP(6), r->VoltHd[0] / 100.0f, r->VoltHd[1] / 100.0f, r->VoltHd[2] / 100.0f, 3);
		enEmit(c, 0, ENP(7), r->Plt[0] / 100.0f, r->Plt[1] / 100.0f, r->Plt[2] / 100.0f, 3);
		snprintf(b, sizeof(b), "],\"info\":[%u,%u,%u,%.1f]}",
			(unsigned)(r->sag[0] + r->sag[1] + r->sag[2] + r->sag[3]),
			(unsigned)(r->swell[0] + r->swell[1] + r->swell[2] + r->swell[3]),
			(unsigned)(r->shortIntr[0] + r->shortIntr[1] + r->shortIntr[2] + r->shortIntr[3]),
			r->Svolt[0] / 100.0f);
		w(c, b);
#undef ENP
	}
	/* ITIC 목록은 /api/evlog?kind=2 (링버퍼 직접 조회)로 분리 */
	w(c, "]}");
	return httpCloseStream(c);
}

/* GET /api/sv300/events — 3CH 알람상태/알람로그/이벤트로그/요약 (Dashboard)
 *  로그는 링버퍼 최신 EV_CAP 건(위 fifoSnap/ringNewest) — Modbus 페이지 창 위치와 무관하게 항상 최신 */
#define EV_CAP  32   /* 채널별 목록 응답 상한 */

static error_t apiEvents(HttpConnection *c)
{
	char b[256];
	int i, k, m, first;

	if (beginJson(c)) return ERROR_WRITE_FAILED;

	/* alarm status: st[32] 중 status!=0 (활성 알람). 상한은 채널별(EV_CAP) — 전역 합산 아님 */
	w(c, "{\"ok\":true,\"status\":[");
	first = 1;
	for (i = 0; i < webNch(); i++) {
		ALARM_STATUS *a = &meter[i].alarm;
		m = 0;
		for (k = 0; k < 32 && m < EV_CAP; k++) {
			if (a->st[k].status) {
				snprintf(b, sizeof(b), "%s{\"chn\":%d,\"chan\":%u,\"count\":%u}",
					first ? "" : ",", i + 1, (unsigned)a->st[k].chan, (unsigned)a->st[k].count);
				w(c, b); first = 0; m++;
			}
		}
	}

	/* alarm log: 링버퍼 최신 EV_CAP 건 */
	w(c, "],\"alarmlog\":[");
	first = 1;
	for (i = 0; i < webNch(); i++) {
		ALARM_FIFO *F = &meter[i].alarmFifo;
		int fr, cnt;
		fifoSnap(F->fr, F->count, N_ALARM_FIFO, &fr, &cnt);
		for (k = 0; k < cnt && k < EV_CAP; k++) {
			ALARM_LOG *g = &F->alog[ringNewest(fr, k, N_ALARM_FIFO)];
			snprintf(b, sizeof(b),
				"%s{\"chn\":%d,\"chan\":%u,\"set\":%u,\"value\":%.2f,\"ts\":%u}",
				first ? "" : ",", i + 1, (unsigned)g->chan, (unsigned)g->status,
				g->value, (unsigned)g->ts);
			w(c, b); first = 0;
		}
	}

	/* event log: 링버퍼 최신 EV_CAP 건 */
	w(c, "],\"eventlog\":[");
	first = 1;
	for (i = 0; i < webNch(); i++) {
		EVENT_FIFO *F = &meter[i].eventFifo;
		int fr, cnt;
		fifoSnap(F->fr, F->count, N_EVENT_FIFO, &fr, &cnt);
		for (k = 0; k < cnt && k < EV_CAP; k++) {
			evRowEmit(c, &F->elog[ringNewest(fr, k, N_EVENT_FIFO)], first, i + 1, 0);
			first = 0;
		}
	}

	/* summary: 표시한 이벤트 로그(채널별 최신 EV_CAP 건)를 타입별 집계(confWebApp 동일). pqEvtCnt는 부팅 시 리셋되어 로그와 어긋나므로 미사용 */
	{
		unsigned sag = 0, sw = 0, sintr = 0, lintr = 0, oc = 0;
		for (i = 0; i < webNch(); i++) {
			EVENT_FIFO *F = &meter[i].eventFifo;
			int fr, cnt;
			fifoSnap(F->fr, F->count, N_EVENT_FIFO, &fr, &cnt);
			for (k = 0; k < cnt && k < EV_CAP; k++) {
				switch (F->elog[ringNewest(fr, k, N_EVENT_FIFO)].type) {
				case E_SAG:   sag++;   break;
				case E_SWELL: sw++;    break;
				case E_sINTR: sintr++; break;
				case E_lINTR: lintr++; break;
				case E_OC:    oc++;    break;
				default: break;
				}
			}
		}
		snprintf(b, sizeof(b),
			"],\"summary\":{\"sag\":%u,\"swell\":%u,\"sintr\":%u,\"lintr\":%u,\"oc\":%u}}",
			sag, sw, sintr, lintr, oc);
		w(c, b);
	}
	return httpCloseStream(c);
}

/* [26/11/19] GET /api/evlog?kind=0|1|2&ch=N&off=0&num=50 — Channel Alarm/Event/Report(ITIC) 탭 이력.
 *  kind 0=알람(활성 status 포함), 1=이벤트, 2=ITIC(CH1 전압 sag/swell/intr/RVC). ch 생략이면 전 채널(ITIC은 CH1).
 *  최신순 off번째부터 num건(최대 EVLOG_NUM_MAX). total=전체 건수(ITIC은 대상 타입만) — 웹은 스크롤 시 이어받는다. */
#define EVLOG_NUM_MAX 64

static error_t apiEvLog(HttpConnection *c)
{
	char b[128];
	const char *q = c->request.queryString;
	int kind = qparam(q, "kind"), ch = qparam(q, "ch"), off = qparam(q, "off"), num = qparam(q, "num");
	int i, i0, i1, k, fr, cnt, first;

	if (kind < 0 || kind > 2) kind = 1;
	if (off < 0) off = 0;
	if (num <= 0 || num > EVLOG_NUM_MAX) num = EVLOG_NUM_MAX;
	if (kind == 2)                          { i0 = 0; i1 = 1; }	/* 전압 공통(M0) */
	else if (ch >= 1 && ch <= webNch())     { i0 = ch - 1; i1 = ch; }
	else                                    { i0 = 0; i1 = webNch(); }

	if (beginJson(c)) return ERROR_WRITE_FAILED;
	w(c, "{\"ok\":true,\"ch\":[");
	for (i = i0; i < i1; i++) {
		first = 1;
		if (kind == 0) {
			ALARM_FIFO *F = &meter[i].alarmFifo;
			ALARM_STATUS *a = &meter[i].alarm;
			fifoSnap(F->fr, F->count, N_ALARM_FIFO, &fr, &cnt);
			snprintf(b, sizeof(b), "%s{\"n\":%d,\"total\":%d,\"status\":[", i > i0 ? "," : "", i + 1, cnt);
			w(c, b);
			for (k = 0; k < 32; k++) {
				if (!a->st[k].status) continue;
				snprintf(b, sizeof(b), "%s{\"chan\":%u,\"count\":%u}", first ? "" : ",",
					(unsigned)a->st[k].chan, (unsigned)a->st[k].count);
				w(c, b); first = 0;
			}
			w(c, "],\"rows\":[");
			first = 1;
			for (k = off; k < cnt && k < off + num; k++) {
				ALARM_LOG *g = &F->alog[ringNewest(fr, k, N_ALARM_FIFO)];
				snprintf(b, sizeof(b), "%s{\"chan\":%u,\"set\":%u,\"value\":%.2f,\"ts\":%u}",
					first ? "" : ",", (unsigned)g->chan, (unsigned)g->status, g->value, (unsigned)g->ts);
				w(c, b); first = 0;
			}
		}
		else {
			EVENT_FIFO *F = &meter[i].eventFifo;
			int total, seen = 0, m = 0;
			fifoSnap(F->fr, F->count, N_EVENT_FIFO, &fr, &cnt);
			total = cnt;
			if (kind == 2) {
				total = 0;
				for (k = 0; k < cnt; k++)
					if (IS_ITIC_EVT(F->elog[ringNewest(fr, k, N_EVENT_FIFO)].type)) total++;
			}
			snprintf(b, sizeof(b), "%s{\"n\":%d,\"total\":%d,\"rows\":[", i > i0 ? "," : "", i + 1, total);
			w(c, b);
			for (k = 0; k < cnt && m < num; k++) {
				ITIC_LOG *e = &F->elog[ringNewest(fr, k, N_EVENT_FIFO)];
				if (kind == 2 && !IS_ITIC_EVT(e->type)) continue;
				if (seen++ < off) continue;
				evRowEmit(c, e, first, 0, kind == 2);
				first = 0; m++;
			}
		}
		w(c, "]}");
	}
	w(c, "]}");
	return httpCloseStream(c);
}

/* POST /api/sv300/command  {cmd} — admin 전용, 대상 명령 레지스터에 0x1234 기록 */
static error_t apiCommand(HttpConnection *c)
{
	char body[96], cmd[32];
	uint16_t addr = 0;

	if (webRole(c) != ROLE_ADMIN)
		return webJsonStatus(c, 403, "{\"ok\":false,\"error\":\"admin only\"}");

	webReadBody(c, body, sizeof(body));
	/* JSON {"cmd":"..."} 에서 값만 추출(간이) */
	{
		char *p = strstr(body, "\"cmd\"");
		int o = 0;
		cmd[0] = 0;
		if (p) { p = strchr(p, ':'); if (p) p = strchr(p, '"'); }
		if (p) { p++; while (*p && *p != '"' && o < (int)sizeof(cmd) - 1) cmd[o++] = *p++; cmd[o] = 0; }
	}

	if      (!strcmp(cmd, "clear_alarm")) addr = MBAD_SET_CMD + 30;   /* clear alarm ALL (7828) */
	else if (!strcmp(cmd, "clear_event")) addr = MBAD_SET_CMD + 34;   /* clear event ALL (7832) */
	else if (!strcmp(cmd, "ack_alarm"))   addr = MBAD_SET_CMD + 46;   /* alarm ack ALL (7844) */
	else if (!strcmp(cmd, "ack_event"))   addr = MBAD_SET_CMD + 50;   /* event ack ALL (7848) */
	else return webJsonStatus(c, 400, "{\"ok\":false,\"error\":\"bad cmd\"}");

	writeMemCb(addr, 0x1234);   /* ALL 대상(offset 0) */
	if (beginJson(c)) return ERROR_WRITE_FAILED;
	w(c, "{\"ok\":true}");
	return httpCloseStream(c);
}

/* [FW UPDATE] 브라우저 업로드 청크버퍼(동시 1개 가정, 스택 절약) */
static uint8_t s_fwUpBuf[1024];

/* POST /api/fwupload — admin, 브라우저에서 선택한 .bin 원시바디를 usrApp.bin으로 FS에 스트리밍 저장 후 검증 */
static error_t apiFwUpload(HttpConnection *c)
{
	void *fh;
	size_t total, got = 0, r;
	int rc, ok;
	char buf[80];

	if (webRole(c) != ROLE_ADMIN)
		return webJsonStatus(c, 403, "{\"ok\":false,\"error\":\"admin only\"}");
	total = c->request.contentLength;
	if (total < 1024 || total > (1024UL * 1024UL))
		return webJsonStatus(c, 400, "{\"ok\":false,\"error\":\"bad size\"}");
	fh = fwBeginWrite();
	if (fh == NULL)
		return webJsonStatus(c, 500, "{\"ok\":false,\"error\":\"fs open failed\"}");
	while (got < total) {
		size_t want = total - got;
		if (want > sizeof(s_fwUpBuf)) want = sizeof(s_fwUpBuf);
		if (httpReadStream(c, s_fwUpBuf, want, &r, 0)) break;
		if (r == 0) break;
		if (fwWrite(fh, s_fwUpBuf, (int)r) != (int)r) break;
		got += r;
	}
	ok = (got == total);
	fwEndWrite(fh, ok);			/* ok=0이면 부분파일 삭제 */
	if (!ok)
		return webJsonStatus(c, 400, "{\"ok\":false,\"error\":\"upload failed\"}");
	rc = fwCheckUsrApp(NULL);	/* 저장 후 서명/크기 검증 */
	if (beginJson(c)) return ERROR_WRITE_FAILED;
	snprintf(buf, sizeof(buf), "{\"ok\":true,\"size\":%u,\"valid\":%s,\"err\":%d}",
	         (unsigned)got, (rc == 0) ? "true" : "false", rc);
	w(c, buf);
	return httpCloseStream(c);
}

/* [26/11/19] 사이드바 로고 — LOGO_FILE(NOR, FS.c logo*). 유무·버전은 RAM 캐시라 화면 갱신마다 FS 를 조회하지 않는다.
 *  형식은 확장자가 아니라 파일 시그니처로 판별: PNG/JPEG/GIF/WEBP 만 허용
 *  (SVG 는 스크립트를 담을 수 있어 제외 — 주소를 직접 열면 장비 웹 권한으로 실행될 위험). 없으면 웹이 글자 'SV300' 표시 */
static int8_t   s_logoState = -1;	/* -1: 미확인, 0: 없음, 1: 있음 */
static uint32_t s_logoVer;

static const char *logoMime(const uint8_t *b, size_t n)
{
	if (n >= 8 && b[0] == 0x89 && b[1] == 'P' && b[2] == 'N' && b[3] == 'G') return "image/png";
	if (n >= 3 && b[0] == 0xFF && b[1] == 0xD8 && b[2] == 0xFF)          return "image/jpeg";
	if (n >= 6 && !memcmp(b, "GIF8", 4))                                   return "image/gif";
	if (n >= 12 && !memcmp(b, "RIFF", 4) && !memcmp(b + 8, "WEBP", 4))     return "image/webp";
	return NULL;
}

/* GET /api/logoinfo — {"ok":true,"logo":0|1,"v":버전} (첫 호출 때만 파일 헤더 확인) */
static error_t apiLogoInfo(HttpConnection *c)
{
	char b[64];
	if (s_logoState < 0) {
		void *fh = logoOpenRead(&s_logoVer);
		s_logoState = fh ? 1 : 0;
		logoClose(fh);
	}
	if (beginJson(c)) return ERROR_WRITE_FAILED;
	snprintf(b, sizeof(b), "{\"ok\":true,\"logo\":%d,\"v\":%u}", s_logoState == 1 ? 1 : 0,
		(unsigned)(s_logoState == 1 ? s_logoVer : 0));
	w(c, b);
	return httpCloseStream(c);
}

/* [26/12/02] GET /api/fsinfo — NOR 남은 공간·조각 모음 결과(Administration System Status).
 *  FS_task 가 1시간마다 점검한 값만 돌려준다(FS 접근 없음). 시각은 UTC epoch, 0 = 없음 */
static error_t apiFsInfo(HttpConnection *c)
{
	char b[300];
	FS_MAINT_INFO fi;
	const RST_INFO *ri = rstInfoGet();

	fsMaintGetInfo(&fi);
	if (beginJson(c)) return ERROR_WRITE_FAILED;
	/* [26/12/14] rc·rt = 리셋 원인·멈춘 태스크, ra = 리셋 직전 생존 시각, bc = 부팅 횟수, boot = 부팅 시각(UTC) */
	snprintf(b, sizeof(b),
		"{\"ok\":true,\"valid\":%u,\"free\":%u,\"chk\":%u,\"dfTs\":%u,\"dfRc\":%d,\"dfMs\":%u,"
		"\"dfFrom\":%u,\"dfTo\":%u,\"dfCnt\":%u,\"dfPost\":%u,"
		"\"rc\":%u,\"rt\":%u,\"rx\":%u,\"ra\":%u,\"bc\":%u,\"boot\":%u}",
		(unsigned)fi.valid, (unsigned)fi.freeKB, (unsigned)fi.checkTs, (unsigned)fi.defragTs, (int)fi.defragRc,
		(unsigned)fi.defragMs, (unsigned)fi.defragKb0, (unsigned)fi.defragKb1, (unsigned)fi.defragCnt,
		(unsigned)fi.postponed,
		(unsigned)ri->cause, (unsigned)ri->task, (unsigned)ri->extStat, (unsigned)ri->lastAlive,
		(unsigned)ri->bootCnt, (unsigned)(sysTick1s - g_upSec));
	w(c, b);
	return httpCloseStream(c);
}

/* GET /api/logo — 이미지 스트림(512B 단위, 읽을 때만 FS 잠금). 웹은 ?v=버전 을 붙여 요청 → 브라우저 캐시 */
static error_t apiLogoGet(HttpConnection *c)
{
	uint8_t buf[512];
	const char *mime;
	void *fh = logoOpenRead(NULL);
	int n;
	error_t e;

	if (fh == NULL)
		return webJsonStatus(c, 404, "{\"ok\":false,\"error\":\"no logo\"}");
	n = logoRead(fh, buf, sizeof(buf));
	mime = (n > 0) ? logoMime(buf, (size_t)n) : NULL;
	if (mime == NULL) {
		logoClose(fh);
		return webJsonStatus(c, 404, "{\"ok\":false,\"error\":\"bad logo\"}");
	}
	httpInitResponseHeader(c);
	c->response.contentType     = mime;
	c->response.chunkedEncoding = TRUE;
	c->response.noCache         = FALSE;
	e = httpWriteHeader(c);
	while (!e && n > 0) {
		e = httpWriteStream(c, buf, (size_t)n);
		if (!e) n = logoRead(fh, buf, sizeof(buf));
	}
	logoClose(fh);
	if (e) return e;
	return httpCloseStream(c);
}

/* POST /api/logo — admin, 원시바디(이미지). 크기·시그니처를 먼저 확인하고(불량이면 기존 로고 유지) LOGO_FILE 에 기록.
 *  기록 중 실패하면 파일을 지워 기본 글자 로고로 돌아간다. */
static error_t apiLogoUpload(HttpConnection *c)
{
	uint8_t buf[512];
	size_t total, got = 0, r, want;
	void *fh;
	int ok;
	uint32_t ver;
	char b[64];

	if (webRole(c) != ROLE_ADMIN)
		return webJsonStatus(c, 403, "{\"ok\":false,\"error\":\"admin only\"}");
	total = c->request.contentLength;
	if (total < 16 || total > LOGO_MAX)
		return webJsonStatus(c, 400, "{\"ok\":false,\"error\":\"size (max 64 KB)\"}");
	want = (total < sizeof(buf)) ? total : sizeof(buf);
	while (got < want) {		/* 시그니처 판별용 첫 청크 */
		if (httpReadStream(c, buf + got, want - got, &r, 0) || r == 0) break;
		got += r;
	}
	if (got < 12 || logoMime(buf, got) == NULL)
		return webJsonStatus(c, 400, "{\"ok\":false,\"error\":\"PNG, JPG, GIF, WEBP only\"}");

	ver = sysTick1s ? sysTick1s : 1u;
	if (ver == s_logoVer) ver++;		/* 같은 초 재업로드도 브라우저 캐시가 바뀌게 */
	fh = logoBeginWrite(ver);
	if (fh == NULL)
		return webJsonStatus(c, 500, "{\"ok\":false,\"error\":\"fs open failed\"}");
	ok = (logoWrite(fh, buf, (int)got) == (int)got);
	while (ok && got < total) {
		want = total - got;
		if (want > sizeof(buf)) want = sizeof(buf);
		if (httpReadStream(c, buf, want, &r, 0) || r == 0) { ok = 0; break; }
		if (logoWrite(fh, buf, (int)r) != (int)r)           { ok = 0; break; }
		got += r;
	}
	ok = ok && (got == total);
	logoEndWrite(fh, ok);
	s_logoState = ok ? 1 : 0;
	s_logoVer   = ok ? ver : 0;
	if (!ok)
		return webJsonStatus(c, 400, "{\"ok\":false,\"error\":\"upload failed\"}");
	if (beginJson(c)) return ERROR_WRITE_FAILED;
	snprintf(b, sizeof(b), "{\"ok\":true,\"v\":%u}", (unsigned)ver);
	w(c, b);
	return httpCloseStream(c);
}

/* POST /api/logoreset — admin, 업로드 로고 삭제 → 기본 글자 로고 */
static error_t apiLogoReset(HttpConnection *c)
{
	if (webRole(c) != ROLE_ADMIN)
		return webJsonStatus(c, 403, "{\"ok\":false,\"error\":\"admin only\"}");
	logoDelete();
	s_logoState = 0;
	s_logoVer   = 0;
	if (beginJson(c)) return ERROR_WRITE_FAILED;
	w(c, "{\"ok\":true}");
	return httpCloseStream(c);
}

/* GET /api/fwstatus — 업로드된 usrApp.bin 검증 상태 */
static error_t apiFwStatus(HttpConnection *c)
{
	char buf[96];
	uint32_t sz = 0;
	int rc;
	if (webRole(c) != ROLE_ADMIN)
		return webJsonStatus(c, 403, "{\"ok\":false,\"error\":\"admin only\"}");
	rc = fwCheckUsrApp(&sz);
	if (beginJson(c)) return ERROR_WRITE_FAILED;
	snprintf(buf, sizeof(buf), "{\"ok\":true,\"valid\":%s,\"err\":%d,\"size\":%u}",
	         (rc == 0) ? "true" : "false", rc, (unsigned)sz);
	w(c, buf);
	return httpCloseStream(c);
}

/* POST /api/fwapply — admin, usrApp.bin 검증 통과 시 리부팅(부트로더가 내부플래시에 굽기) */
static error_t apiFwApply(HttpConnection *c)
{
	char buf[80];
	int rc;
	if (webRole(c) != ROLE_ADMIN)
		return webJsonStatus(c, 403, "{\"ok\":false,\"error\":\"admin only\"}");
	rc = fwCheckUsrApp(NULL);
	if (rc != 0) {
		snprintf(buf, sizeof(buf), "{\"ok\":false,\"error\":\"invalid firmware\",\"err\":%d}", rc);
		return webJsonStatus(c, 400, buf);
	}
	if (beginJson(c)) return ERROR_WRITE_FAILED;
	w(c, "{\"ok\":true,\"rebooting\":true}");
	rstMark(RST_FWUPD, 0);	/* [26/12/14] 리셋 원인 = FW 업데이트 */
	reqReboot(0x1234);	/* 지연 리부팅(플래그) → 응답 flush 후 부트로더가 usrApp.bin 굽기 */
	return httpCloseStream(c);
}

/*============================ Setup: 레지스터 R/W ==========================*/
/* JSON 본문에서 정수/문자열 값 추출(간이 파서) */
static unsigned long jsonNum(const char *body, const char *key)
{
	char pat[20];
	const char *p;
	snprintf(pat, sizeof(pat), "\"%s\"", key);
	p = strstr(body, pat);
	if (!p) return 0;
	p = strchr(p + strlen(pat), ':');
	if (!p) return 0;
	return strtoul(p + 1, NULL, 10);   /* u32 및 음수(2's complement wrap) 처리 */
}

/* JSON 문자열 값 추출 — 1:성공, 0:키 없음, -1:형식/문자 오류.
 * 허용 문자 = 출력 가능 ASCII(0x20~0x7E) 중 '"'·'\\' 제외(SNMP DisplayString, 응답 JSON 이스케이프 불필요) */
static int jsonStr(const char *body, const char *key, char *out, int size)
{
	char pat[24];
	const char *p;
	int n = 0;

	snprintf(pat, sizeof(pat), "\"%s\"", key);
	p = strstr(body, pat);
	if (!p) return 0;
	p = strchr(p + strlen(pat), ':');
	if (!p) return -1;
	p++;
	while (*p == ' ') p++;
	if (*p++ != '"') return -1;
	while (*p && *p != '"') {
		if (*p < 0x20 || *p > 0x7e || *p == '\\' || n >= size - 1) return -1;
		out[n++] = *p++;
	}
	if (*p != '"') return -1;
	out[n] = 0;
	return 1;
}

/* 쿼리스트링 정수 파라미터(없으면 -1) */
static int qparam(const char *qs, const char *key)
{
	char pat[16];
	const char *p;
	snprintf(pat, sizeof(pat), "%s=", key);
	p = strstr(qs ? qs : "", pat);
	if (!p) return -1;
	return atoi(p + strlen(pat));
}

static uint16_t rdReg(uint16_t a) { uint16_t v = 0; readMemCb(a, &v); return v; }

/* 설정 필드 테이블(General 탭) — 주소는 펌웨어 ground truth(CH1 base) */
enum { WT_U16, WT_U32, WT_I16, WT_BOOL, WT_IP, WT_STR, WT_SERIAL, WT_MAC, WT_FWDATE, WT_FWVER, WT_CURIP };
static const char *wtName(uint8_t t)
{
	switch (t) {
	case WT_U32:  return "u32";
	case WT_I16:  return "i16";
	case WT_BOOL: return "bool";
	case WT_IP:   return "ip";
	case WT_STR:  case WT_SERIAL: case WT_MAC: case WT_FWDATE:
	case WT_FWVER: case WT_CURIP: return "str";  /* 읽기전용 표시 */
	default:      return "u16";
	}
}

typedef struct {
	const char *k, *label;
	uint16_t    addr;
	uint8_t     type, card, ro, nw;
} GField;

/* card: 0=Device Information, 1=Communication, 2=Metering(종전 ETC), 3=(비움, 종전 Status), 4=SNMP, 5=MQTT, 6=Remote Link,
 *       7=Test Mode(Administration 에서만 표시)
 * 설정 영역 주소는 MBAD_SET_FIELD()로 구조체에서 계산(2026-10-28 통신 설정 410워드 재배치). nw=문자열 워드 수 */
#define SF(f)	MBAD_SET_FIELD(f)
static const GField GEN[] = {
	{ "serial",          "Serial Number",        7070, WT_SERIAL, 0, 1, 0 },
	{ "mac",             "MAC Address",          7076, WT_MAC,    0, 1, 0 },
	/* 7086~7101은 METER_INFO(base 7070) 오버레이. hwModel(7086) 추가(260812)로 뒤가 한 칸씩
	 * 밀렸으므로 meter.h METER_INFO 정의를 ground truth로 삼는다(TOT_sts=7101, feeder_cnt=7102). */
	{ "hw_version",      "HW Version",           7087, WT_U16,    0, 1, 0 },
	{ "fw_version",      "FW Version",           7088, WT_FWVER,  0, 1, 0 },
	{ "fw_build",        "FW Build Date",        7089, WT_FWDATE, 0, 1, 0 },
	/* [26/11/19] card 3(Status: Heart Bit~TOT STS, 7092~7101)은 설정이 아니라 실시간 상태라 General 에서 빼고
	 * Administration 'System Status' 카드(웹 SYSST, /api/regs 7092 n=10)로 옮김 */
	/* card 1 = Communication — Ethernet → Modbus → SNTP */
	/* 실제 사용 중인 IPv4 주소(DHCP 할당·AutoIP·고정) — 레지스터 아님(addr 0), 아래 IP Address 는 고정 IP 설정값 */
	{ "cur_ip",          "Current IP",           0,                     WT_CURIP, 1, 1, 0 },
	{ "dhcp",           "DHCP",                 SF(comm.dhcpEn),       WT_BOOL, 1, 0, 0 },
	{ "ip",              "IP Address",           SF(comm.ip0),          WT_IP,   1, 0, 0 },
	{ "subnet",          "Subnet Mask",          SF(comm.sm0),          WT_IP,   1, 0, 0 },
	{ "gateway",         "Gateway",              SF(comm.gw0),          WT_IP,   1, 0, 0 },
	{ "dns",             "DNS Server",           SF(comm.dns0),         WT_IP,   1, 0, 0 },
	{ "mb_tcp",          "Modbus TCP",           SF(comm.mbTcpEn),      WT_BOOL, 1, 0, 0 },
	{ "tcp_port",        "TCP Port",             SF(comm.tcpPort),      WT_U16,  1, 0, 0 },
	{ "device_id",       "Device ID",            SF(comm.devId),        WT_U16,  1, 0, 0 },
	{ "sntp",            "SNTP",                 SF(comm.useSntp),      WT_BOOL, 1, 0, 0 },
	{ "sntp_server",     "SNTP Server",          SF(comm.sntpServer),   WT_STR,  1, 0, COMM_STR_S / 2 },
	{ "sntp_interval",   "SNTP Interval (min)",  SF(comm.sntpInterval), WT_U16,  1, 0, 0 },
	/* card 4 = SNMP — 숫자형. 문자열(커뮤니티·Contact/Location·v3)은 /api/snmp로 카드에 덧붙임 */
	{ "snmp",            "SNMP",                 SF(comm.snmpEn),       WT_BOOL, 4, 0, 0 },
	{ "snmp_ver",        "SNMP Version",         SF(comm.snmpVer),      WT_U16,  4, 0, 0 },
	{ "snmp_v3proto",    "v3 Auth Protocol",     SF(comm.snmpV3AuthProto), WT_U16, 4, 0, 0 },
	{ "snmp_trap",       "Trap",                 SF(comm.trapEn),       WT_BOOL, 4, 0, 0 },
	{ "trap_ip",         "Trap Server",          SF(comm.trap_ip),      WT_IP,   4, 0, 0 },
	/* card 5 = MQTT — 부팅 시 반영.
	 * [26/11/20] 용어 통일(MQTT 규격·주요 도구 기준): User→Username, Interval→Publish Interval. Broker·Client ID·Topic 유지
	 * (SV900 의 Host/Device ID 는 Broker/Client ID 로 맞출 것). 화면 순서 = 접속 → 인증 → 발행 (주소 불변) */
	{ "mqtt",            "MQTT",                 SF(comm.mqttEn),       WT_BOOL, 5, 0, 0 },
	{ "mqtt_host",       "Broker",               SF(comm.mqttHost),     WT_STR,  5, 0, COMM_STR_L / 2 },
	{ "mqtt_port",       "Port",                 SF(comm.mqttPort),     WT_U16,  5, 0, 0 },
	{ "mqtt_client",     "Client ID",            SF(comm.mqttClientId), WT_STR,  5, 0, COMM_STR_S / 2 },
	{ "mqtt_user",       "Username",             SF(comm.mqttUser),     WT_STR,  5, 0, COMM_STR_S / 2 },
	{ "mqtt_pass",       "Password",             SF(comm.mqttPass),     WT_STR,  5, 0, COMM_STR_S / 2 },
	{ "mqtt_topic",      "Topic",                SF(comm.mqttTopic),    WT_STR,  5, 0, COMM_STR_L / 2 },
	{ "mqtt_interval",   "Publish Interval (sec)", SF(comm.mqttInterval), WT_U16, 5, 0, 0 },
	{ "mqtt_keepalive",  "Keep Alive (sec)",     SF(comm.mqttKeepAlive),WT_U16,  5, 0, 0 },
	{ "mqtt_qos",        "QoS",                  SF(comm.mqttQos),      WT_U16,  5, 0, 0 },
	{ "mqtt_retain",     "Retain",               SF(comm.mqttRetain),   WT_BOOL, 5, 0, 0 },
	/* card 6 = Remote Link — 원격 대시보드 서명링크(기본 꺼짐, 저장 즉시 반영). 접속 기록은 /api/remotelog로 덧붙임 */
	{ "remote_link",     "Signed Link Login",    SF(comm.remoteEn),     WT_BOOL, 6, 0, 0 },
	/* card 2 = Metering(웹 표시명, 26/11/20 'ETC' 에서 변경) */
	{ "freq",            "Frequency (Hz)",       SF(freq),              WT_U16,  2, 0, 0 },
	{ "va_type",         "VA Type",              SF(etc.VA_type),       WT_U16,  2, 0, 0 },
	{ "pf_sign",         "PF Sign",              SF(etc.PF_sign),       WT_U16,  2, 0, 0 },
	{ "demand_interval", "Demand Interval (min)",SF(etc.interval),      WT_U16,  2, 0, 0 },
	{ "target_demand",   "Target Demand (W)",    SF(etc.P_target),      WT_U32,  2, 0, 0 },
	/* Auto Rotation은 미사용이라 UI에서 제거 — 레지스터 자체는 그대로 둔다 */
	/* card 7 = Test Mode — Configuration 에는 안 그리고 Administration 'Test Mode' 카드(웹 tmLoad/tmSave)에서 편집.
	 * [26/11/20] 실제 계측 대신 임의 데이터를 내는 기능이라 Metering 에서 분리(현장에서 실수로 켜지 않게).
	 * Test Interval = Test_task(meter.c)가 시험용 임의 데이터를 만드는 주기(초, 0=5초), 둘 다 부팅 시 반영 */
	{ "test_mode",       "Test Mode",            SF(etc.testMode),      WT_BOOL, 7, 0, 0 },
	{ "update_interval", "Test Interval (sec)",  SF(etc.testMode_Period),WT_U16, 7, 0, 0 },
	{ "minmax_reset",    "Max/Min Reset",        SF(etc.maxminItv),     WT_U16,  2, 0, 0 },
	/* [26/11/20] Communication(SNTP 아래) → Metering 맨 아래로 이동 — 레지스터는 comm.timezone 그대로 */
	{ "timezone",        "Timezone",             SF(comm.timezone),     WT_I16,  2, 0, 0 },
};
#define GEN_N ((int)(sizeof(GEN) / sizeof(GEN[0])))

/* GET /api/general — 설정 필드 배열(값 포함) */
static error_t apiGeneral(HttpConnection *c)
{
	char b[280], val[80];
	int i, k;

	if (beginJson(c)) return ERROR_WRITE_FAILED;
	w(c, "{\"ok\":true,\"fields\":[");
	for (i = 0; i < GEN_N; i++) {
		const GField *f = &GEN[i];
		if (f->type == WT_SERIAL) {
			METER_INFO *inf = &meter[0].info;
			snprintf(val, sizeof(val), "\"%02x%02x%02x%02x%02x%02x\"",
				inf->sn[0] & 0xff, inf->sn[1] & 0xff, inf->sn[2] & 0xff,
				inf->sn[3] & 0xff, inf->sn[4] & 0xff, inf->sn[5] & 0xff);
		} else if (f->type == WT_MAC) {
			METER_INFO *inf = &meter[0].info;
			snprintf(val, sizeof(val), "\"%02x:%02x:%02x:%02x:%02x:%02x\"",
				inf->mac_msb[0] & 0xff, inf->mac_msb[1] & 0xff, inf->mac[0] & 0xff,
				inf->mac[1] & 0xff, inf->mac[2] & 0xff, inf->mac[3] & 0xff);
		} else if (f->type == WT_FWDATE) {
			METER_INFO *inf = &meter[0].info;
			snprintf(val, sizeof(val), "\"%04u-%02u-%02u\"",
				(unsigned)inf->fwBuildYear, (unsigned)inf->fwBuildMon, (unsigned)inf->fwBuildDay);
		} else if (f->type == WT_FWVER) {
			/* 시리얼 콘솔 배너와 동일 표기 — meter.c: "V%02X.%02X" (FW_VER 상·하위 바이트) */
			uint16_t v = rdReg(f->addr);
			snprintf(val, sizeof(val), "\"V%02X.%02X\"", (v >> 8) & 0xff, v & 0xff);
		} else if (f->type == WT_CURIP) {
			/* 인터페이스의 유효 주소 전부 — 169.254.x.x 는 AutoIP 표시 */
			NetInterface *it = netGetDefaultInterface();
			int o = 0;
			o += snprintf(val + o, sizeof(val) - o, "\"");
			for (k = 0; k < IPV4_ADDR_LIST_SIZE; k++) {
				Ipv4AddrEntry *e = &it->ipv4Context.addrList[k];
				const uint8_t *p = (const uint8_t *)&e->addr;
				if (e->state != IPV4_ADDR_STATE_VALID) continue;
				o += snprintf(val + o, sizeof(val) - o, "%s%u.%u.%u.%u%s", o > 1 ? ", " : "",
					p[0], p[1], p[2], p[3], (p[0] == 169 && p[1] == 254) ? " (Auto IP)" : "");
			}
			snprintf(val + o, sizeof(val) - o, "%s\"", o > 1 ? "" : "none");
		} else if (f->type == WT_IP) {
			snprintf(val, sizeof(val), "\"%u.%u.%u.%u\"",
				rdReg(f->addr), rdReg(f->addr + 1), rdReg(f->addr + 2), rdReg(f->addr + 3));
		} else if (f->type == WT_STR) {
			char s[COMM_STR_L + 2];		/* 최장 문자열(MQTT 브로커·토픽 64자) */
			int o = 0;
			for (k = 0; k < f->nw && o < (int)sizeof(s) - 2; k++) {
				uint16_t wd = rdReg(f->addr + k);
				char c0 = (char)(wd & 0xff), c1 = (char)((wd >> 8) & 0xff);
				if (c0 < 0x20 || c0 > 0x7e || c0 == '"' || c0 == '\\') { if (c0 == 0) break; c0 = ' '; }
				s[o++] = c0;
				if (c1 < 0x20 || c1 > 0x7e || c1 == '"' || c1 == '\\') { if (c1 == 0) break; c1 = ' '; }
				s[o++] = c1;
			}
			s[o] = 0;
			snprintf(val, sizeof(val), "\"%s\"", s);
		} else if (f->type == WT_U32) {
			uint32_t v = rdReg(f->addr) | ((uint32_t)rdReg(f->addr + 1) << 16);
			snprintf(val, sizeof(val), "%u", v);
		} else if (f->type == WT_I16) {
			snprintf(val, sizeof(val), "%d", (int)(int16_t)rdReg(f->addr));
		} else {
			snprintf(val, sizeof(val), "%u", rdReg(f->addr));
		}
		snprintf(b, sizeof(b),
			"%s{\"k\":\"%s\",\"label\":\"%s\",\"addr\":%u,\"type\":\"%s\",\"card\":%u,\"ro\":%u,\"nw\":%u,\"val\":%s}",
			i ? "," : "", f->k, f->label, f->addr, wtName(f->type), f->card, f->ro, f->nw, val);
		w(c, b);
	}
	w(c, "]}");
	return httpCloseStream(c);
}

/* GET /api/regs?addr=A&n=N — 원시 워드 블록(PT/CT/IO는 클라이언트에서 디코드) */
static error_t apiRegs(HttpConnection *c)
{
	char b[48];
	int addr = qparam(c->request.queryString, "addr");
	int n    = qparam(c->request.queryString, "n");
	int i;

	if (addr < 0 || n <= 0 || n > 256)
		return webJsonStatus(c, 400, "{\"ok\":false,\"error\":\"range\"}");

	if (beginJson(c)) return ERROR_WRITE_FAILED;
	snprintf(b, sizeof(b), "{\"ok\":true,\"addr\":%d,\"words\":[", addr);
	w(c, b);
	for (i = 0; i < n; i++) {
		snprintf(b, sizeof(b), "%s%u", i ? "," : "", rdReg((uint16_t)(addr + i)));
		w(c, b);
	}
	w(c, "]}");
	return httpCloseStream(c);
}

/* POST /api/setreg  {addr,type,val} — admin, 단일/2워드 레지스터 쓰기 */
static error_t apiSetReg(HttpConnection *c)
{
	char body[128], type[8];
	long addr;
	unsigned long val;
	int r;

	if (webRole(c) != ROLE_ADMIN)
		return webJsonStatus(c, 403, "{\"ok\":false,\"error\":\"admin only\"}");

	webReadBody(c, body, sizeof(body));
	addr = (long)jsonNum(body, "addr");
	val  = jsonNum(body, "val");
	{ /* type 문자열 추출 */
		char *p = strstr(body, "\"type\"");
		int o = 0; type[0] = 0;
		if (p) p = strchr(p, ':');
		if (p) p = strchr(p, '"');
		if (p) { p++; while (*p && *p != '"' && o < (int)sizeof(type) - 1) type[o++] = *p++; type[o] = 0; }
	}
	if (addr <= 0)
		return webJsonStatus(c, 400, "{\"ok\":false,\"error\":\"addr\"}");

	r = writeMemCb((uint16_t)addr, (uint16_t)(val & 0xffff));
	if (!strcmp(type, "u32"))
		writeMemCb((uint16_t)(addr + 1), (uint16_t)((val >> 16) & 0xffff));

	if (beginJson(c)) return ERROR_WRITE_FAILED;
	w(c, r == 0 ? "{\"ok\":true}" : "{\"ok\":false,\"error\":\"write rejected\"}");
	return httpCloseStream(c);
}

/* GET /api/snmp — SNMP 문자열(통신 설정 comm, Modbus 7300~7395). 화면 표시는 종전대로 —
 * 커뮤니티는 기본값 여부만, v3 비밀번호는 설정 여부만 내려준다(Modbus로는 읽을 수 있음) */
static error_t apiSnmpGet(HttpConnection *c)
{
	const COMM_CFG *s = &meter[0].setting.comm;		/* 저장 대기값 포함(Modbus 쓰기와 같은 곳) */
	char b[160];

	if (beginJson(c)) return ERROR_WRITE_FAILED;
	snprintf(b, sizeof(b), "{\"ok\":true,\"commDefault\":%s,\"contact\":\"%s\",",
		strcmp(s->snmpCommunity, "public") ? "false" : "true", s->snmpContact);
	w(c, b);
	snprintf(b, sizeof(b), "\"location\":\"%s\",", s->snmpLocation);
	w(c, b);
	snprintf(b, sizeof(b), "\"v3user\":\"%s\",\"v3auth\":%s,\"v3priv\":%s}", s->snmpV3User,
		s->snmpV3AuthPass[0] ? "true" : "false", s->snmpV3PrivPass[0] ? "true" : "false");
	w(c, b);
	return httpCloseStream(c);
}

/* POST /api/snmp {community?,contact?,location?,v3user?,v3auth?,v3priv?} — admin.
 * 통신 설정(meter[0].setting.comm)에 기록 — 화면의 Save가 이어서 /api/savecfg(7799)로 영속화.
 * 적용은 다음 부팅(v3 키는 부팅 시 비밀번호로 계산) */
static error_t apiSnmpSet(HttpConnection *c)
{
	char body[320];		/* 6항목×31자 + 키·따옴표 ≈ 270B — HTTP 태스크 스택(2.5KB) 고려해 최소화 */
	char comm[COMM_STR_S], cont[COMM_STR_S], loc[COMM_STR_S];
	char v3u[COMM_STR_S], v3a[COMM_STR_S], v3p[COMM_STR_S];
	COMM_CFG *s = &meter[0].setting.comm;
	int rc, rt, rl, ru, ra, rp;

	if (webRole(c) != ROLE_ADMIN)
		return webJsonStatus(c, 403, "{\"ok\":false,\"error\":\"admin only\"}");

	webReadBody(c, body, sizeof(body));
	rc = jsonStr(body, "community", comm, sizeof(comm));
	rt = jsonStr(body, "contact",   cont, sizeof(cont));
	rl = jsonStr(body, "location",  loc,  sizeof(loc));
	ru = jsonStr(body, "v3user",    v3u,  sizeof(v3u));
	ra = jsonStr(body, "v3auth",    v3a,  sizeof(v3a));
	rp = jsonStr(body, "v3priv",    v3p,  sizeof(v3p));
	if (rc < 0 || rt < 0 || rl < 0 || ru < 0 || ra < 0 || rp < 0)
		return webJsonStatus(c, 400, "{\"ok\":false,\"error\":\"ASCII only, max 31, no \\\" or \\\\\"}");
	if (rc > 0 && (comm[0] == 0 || strchr(comm, ' ')))
		return webJsonStatus(c, 400, "{\"ok\":false,\"error\":\"community: 1~31 chars, no space\"}");
	if (ru > 0 && (v3u[0] == 0 || strchr(v3u, ' ')))
		return webJsonStatus(c, 400, "{\"ok\":false,\"error\":\"v3 user: 1~31 chars, no space\"}");
	if ((ra > 0 && strlen(v3a) < 8) || (rp > 0 && strlen(v3p) < 8))
		return webJsonStatus(c, 400, "{\"ok\":false,\"error\":\"v3 password: 8~31 chars\"}");
	if ((ra > 0 || rp > 0) && (ru > 0 ? v3u[0] : s->snmpV3User[0]) == 0)
		return webJsonStatus(c, 400, "{\"ok\":false,\"error\":\"v3 user required\"}");
	if (rp > 0 && ra <= 0 && s->snmpV3AuthPass[0] == 0)
		return webJsonStatus(c, 400, "{\"ok\":false,\"error\":\"v3 auth password required before priv\"}");

	if (rc > 0) strcpy(s->snmpCommunity, comm);
	if (rt > 0) strcpy(s->snmpContact, cont);
	if (rl > 0) strcpy(s->snmpLocation, loc);
	if (ru > 0) strcpy(s->snmpV3User, v3u);
	if (ra > 0) strcpy(s->snmpV3AuthPass, v3a);
	if (rp > 0) strcpy(s->snmpV3PrivPass, v3p);

	if (beginJson(c)) return ERROR_WRITE_FAILED;
	w(c, "{\"ok\":true}");
	return httpCloseStream(c);
}

/* POST /api/savecfg — admin, save settings(7799) 명령으로 설정 영속화 */
static error_t apiSaveCfg(HttpConnection *c)
{
	if (webRole(c) != ROLE_ADMIN)
		return webJsonStatus(c, 403, "{\"ok\":false,\"error\":\"admin only\"}");
	writeMemCb(MBAD_SET_CMD + 1, 0x1234);	/* save settings (7799) */
	if (beginJson(c)) return ERROR_WRITE_FAILED;
	w(c, "{\"ok\":true}");
	return httpCloseStream(c);
}

/*============================ 임베디드 SPA =================================*/
/*  ※ C 이스케이프 최소화: HTML/SVG 속성=작은따옴표, CSS 문자열=작은따옴표, JS=백틱/작은따옴표. */
/* [내장 웹 gzip] 아래 INDEX_HTML 은 화면 원본(편집은 계속 여기서). 컴파일되지 않고,
 *  Keil Before Build 의 tools/gen_web_gz.ps1 이 이 문자열을 gzip 해 web_index_gz.h(INDEX_HTML_GZ)를 만든다.
 *  펌웨어에는 압축본만 들어감(내부 플래시 절약: 약 92KB -> 28KB). */
#if 0
static const char INDEX_HTML[] =
"<!doctype html><html lang='en' data-theme='dark'><head><meta charset='utf-8'>\n"
"<meta name='viewport' content='width=device-width,initial-scale=1'>\n"
"<link rel='icon' href='data:,'>\n"
"<title>SV300 · Web</title>\n"
"<script>(function(){try{document.documentElement.setAttribute('data-theme',localStorage.getItem('theme')||'dark');}catch(e){}})();</script>\n"
"<style>\n"
/* [26/11/19] 색 — SV900 CSS(Tailwind gray) 값: 다크 본문 gray-900 #111827, 카드 gray-800 #1f2937, 선 gray-700/60,
   입력칸 gray-900/30 / 라이트 본문 gray-100, 카드 흰색, 선 gray-200 */
":root{--bg:#111827;--panel:#1f2937;--panel2:#2b3544;--line:rgba(55,65,81,.6);--inp:rgba(17,24,39,.3);--fg:#f3f4f6;--muted:#9ca3af;--accent:#3b82f6;--ok:#22c55e;--warn:#f59e0b;--bad:#ef4444;--purple:#8b5cf6;--cyan:#22d3ee}\n"
"html[data-theme=light]{--bg:#f3f4f6;--panel:#fff;--panel2:#f3f4f6;--line:#e5e7eb;--inp:#fff;--fg:#1f2937;--muted:#6b7280}\n"
"html[data-theme=light] .topbar nav a.on,html[data-theme=light] .sitem.active{color:#0f172a}\n"
"html[data-theme=light] .role.admin{background:#fef3c7;color:#b45309}html[data-theme=light] .role.viewer{background:#e0f2fe;color:#0369a1}\n"
"html[data-theme=light] .ptab .ph{background:#dbe4ee;color:#1e293b}html[data-theme=light] .gauge .gtrack{stroke:#e2e8f0}\n"
"*{box-sizing:border-box}body{margin:0;background:var(--bg);color:var(--fg);font-family:'Segoe UI',-apple-system,Roboto,'Malgun Gothic',sans-serif;font-size:14px}\n"
"a{color:var(--accent);text-decoration:none}a:hover{text-decoration:underline}\n"
".mono{font-family:'Consolas',monospace}\n"
/* topbar */
/* 상단바 — SV900 기준: 본문과 같은 배경, 왼쪽 위치 아이콘+페이지 이름, 오른쪽 시각·계정·아이콘 버튼 */
".topbar{display:flex;align-items:center;gap:20px;height:56px;padding:0 22px;background:var(--bg);border-bottom:1px solid var(--line)}\n"
".crumb{display:flex;align-items:center;gap:8px;font-family:Inter,Pretendard,'Segoe UI',-apple-system,Roboto,'Malgun Gothic',sans-serif;font-size:15px;font-weight:600;color:var(--muted)}\n"
".crumb svg{width:18px;height:18px;fill:#3b82f6;stroke:none}.crumb b{color:var(--fg);font-weight:600}\n"
".tbtn{display:inline-flex;align-items:center;justify-content:center;width:32px;height:32px;border:0;border-radius:8px;background:transparent;color:var(--muted);cursor:pointer;font-size:15px}\n"
".tbtn:hover{background:var(--panel2);color:var(--fg)}\n"
".avatar{display:inline-flex;align-items:center;gap:8px;color:var(--fg);font-weight:600;font-size:13.5px}\n"
".avatar svg{width:28px;height:28px;border-radius:50%;background:#3b82f6;fill:#fff;stroke:none}\n"
".topbar nav{display:flex;gap:14px}.topbar nav a{color:var(--fg);padding:4px 8px;border-radius:6px;cursor:pointer}\n"
".topbar nav a:hover{background:var(--panel2);text-decoration:none}\n"
".topbar nav a.on{background:var(--panel2);color:#fff;box-shadow:inset 0 -2px 0 var(--accent)}\n"
".topbar .status{margin-left:auto;display:flex;align-items:center;gap:12px;color:var(--muted)}\n"
".status .clock{font-family:'Consolas',monospace;font-size:12.5px;color:var(--muted)}\n"
".role{padding:2px 8px;border-radius:10px;font-size:12px}.role.admin{background:#3b2a12;color:var(--warn)}.role.viewer{background:#12263b;color:#7dd3fc}\n"
".btn-sm{font-size:12px;padding:3px 8px;border:1px solid var(--line);border-radius:6px;color:var(--fg);background:var(--panel2);cursor:pointer}\n"
/* layout/sidebar */
/* [26/11/19] SV900 레이아웃: [사이드바(화면 높이 전체, 고정)] [상단바 56px + 본문] */
".layout{display:flex;align-items:flex-start;min-height:100vh}.mainc{flex:1;min-width:0;display:flex;flex-direction:column}\n"
/* 사이드바 배경·선택 표시 — SV900 기준: 남색 계열 배경, 선택 항목은 둥근 밝은 박스(왼쪽 막대 없음) + 보라 아이콘 */
/* [26/11/19] SV900: 사이드바 = 카드색, 선택 항목 = 보라(violet-500 #8470ff) 대각 그라데이션 */
":root{--side:#1f2937;--sideAct:linear-gradient(135deg,rgba(132,112,255,.24),rgba(132,112,255,.04))}html[data-theme=light]{--side:#fff;--sideAct:linear-gradient(135deg,rgba(132,112,255,.12),rgba(132,112,255,.04))}\n"
".sidebar{width:216px;flex-shrink:0;background:var(--side);border-right:1px solid var(--line);padding:0 12px 24px;position:sticky;top:0;height:100vh;overflow-y:auto}\n"
/* [26/11/19] 사이드바 로고: 이미지는 높이 40px 안에 비율 유지, 기본은 굵은 기울임 글자 */
".sbrand{display:flex;align-items:center;height:56px;padding:0 24px;margin:0 -12px 10px;border-bottom:1px solid var(--line)}.sbrand img{max-height:40px;max-width:100%;object-fit:contain;display:block}\n"
".sbtxt{font-family:Inter,Pretendard,'Segoe UI',sans-serif;font-size:24px;font-weight:800;font-style:italic;letter-spacing:.5px;color:var(--accent)}.lgpv img{max-height:32px;max-width:170px;display:block}.lgpv .sbtxt{font-size:18px}\n"
/* 메뉴 글꼴·아이콘 — SV900 기준: 굵은 산세리프 14.5px, 회색 선형 아이콘(활성 시 보라). 웹폰트 미사용(현장 오프라인·플래시) — Inter/Pretendard 가 PC에 있으면 사용 */
".sitem{display:flex;align-items:center;gap:12px;padding:10px 12px;border-radius:8px;color:var(--fg);font-family:Inter,Pretendard,'Segoe UI',-apple-system,Roboto,'Malgun Gothic',sans-serif;font-size:14px;font-weight:500;margin:3px 0;border-radius:10px;cursor:pointer}\n"
/* [26/11/19] 글자 굵기 SV900(text-sm font-medium = 14px/500)과 동일 — 선택 메뉴도 굵기는 그대로, 배경·색으로만 구분 */
".sitem:hover{background:rgba(255,255,255,.04);text-decoration:none}.sitem.active{background:var(--sideAct);color:#fff}\n"
"html[data-theme=light] .sitem:hover{background:rgba(15,23,42,.04)}html[data-theme=light] .sitem.active .ico{stroke:#8470ff}\n"
".sitem .ico{width:18px;height:18px;flex-shrink:0;fill:none;stroke:var(--muted);stroke-width:1.8;stroke-linecap:round;stroke-linejoin:round}\n"
".sitem:hover .ico{stroke:var(--fg)}.sitem.active .ico{stroke:#8470ff}\n"
".poll-toggle{margin-top:18px;padding:12px 11px 0;border-top:1px solid var(--line)}\n"
".poll-toggle label{display:flex;align-items:center;gap:8px;color:var(--muted);font-size:12.5px;cursor:pointer}\n"
".poll-state{margin-left:auto;background:var(--ok);color:#06281a;font-weight:700;font-size:10px;padding:2px 8px;border-radius:10px}.poll-state.off{background:var(--muted);color:#10202e}\n"
".container{flex:1;min-width:0;margin:14px 0;padding:0 14px;max-width:none}\n"
/* card/login/buttons */
".card{background:var(--panel);border:1px solid var(--line);border-radius:12px;padding:22px;margin-bottom:18px}\n"
".login{max-width:360px;margin:8vh auto}.card h1{margin:0 0 4px;font-size:20px}.sub{color:var(--muted);margin:0 0 16px}\n"
"label{display:block;margin:10px 0;color:var(--muted);font-size:13px}\n"
"input,select{width:100%;margin-top:5px;padding:9px 10px;background:var(--inp);color:var(--fg);border:1px solid var(--line);border-radius:8px;font-size:14px}\n"
"input:focus,select:focus{outline:none;border-color:var(--accent)}\n"
".btn{padding:9px 16px;border:1px solid var(--line);background:var(--panel2);color:var(--fg);border-radius:8px;cursor:pointer;font-size:14px}\n"
".btn:hover{border-color:var(--accent)}.btn.primary{background:var(--accent);border-color:var(--accent);color:#fff}.btn:disabled{opacity:.4;cursor:not-allowed}\n"
".btn.warn{background:var(--warn);border-color:var(--warn);color:#1a212b;font-weight:600}\n"
".alert.err{background:#3a1620;color:#fca5a5;border:1px solid #5b2230;padding:10px 12px;border-radius:8px;margin:10px 0}\n"
".hint{color:var(--muted);font-size:12px;margin-top:14px}\n"
/* [26/11/20] 로그인 글꼴 SV900(Inter, Tailwind): 제목 30px/700, 라벨 14px/500 본문색. Inter 미설치 PC 는 Segoe UI 로 대체(장비 내장 안 함) */
"#v-login{font-family:Inter,Pretendard,'Segoe UI',-apple-system,Roboto,'Malgun Gothic',sans-serif}#v-login h1{font-size:30px;font-weight:700;letter-spacing:-.01em;margin:0 0 6px}\n"
"#v-login label{font-size:14px;font-weight:500;color:var(--fg)}#v-login input{font-family:inherit}#v-login .btn{font-family:inherit;font-weight:600}\n"
/* dashboard */
".dash{display:flex;flex-direction:column;height:calc(100vh - 56px - 28px);min-height:560px}\n"
".dash h1{font-size:19px;font-weight:800;margin:0}\n"
".dhead{display:flex;align-items:center;gap:14px;margin:0 0 6px}.dchs{display:flex;gap:6px}\n"
".dchb{background:var(--panel);border:1px solid var(--line);border-radius:6px;padding:4px 12px;font-weight:800;font-size:12.5px;cursor:pointer;color:var(--muted)}\n"
".dchb.ok{color:var(--ok)}.dchb.al{color:var(--bad)}.dchb.on{background:var(--panel2);border-color:var(--accent);box-shadow:inset 0 -2px 0 var(--accent)}\n"
".dstatus{color:var(--muted);font-size:11px;margin:0 0 8px;font-family:'Consolas',monospace;display:flex;align-items:center;gap:14px;flex-wrap:wrap}\n"
".dstatus .on{color:var(--ok)}.dstatus .bad{color:var(--bad)}.dstatus .dmeas{color:var(--fg)}.dstatus .dmeas::before{content:'\\1F552 '}\n"
".dgrid{display:grid;grid-template-columns:repeat(3,minmax(0,1fr));gap:14px;align-items:stretch;flex:1 1 0;min-height:0}\n"
".dgrid2{display:grid;grid-template-columns:repeat(3,minmax(0,1fr));gap:14px;margin-top:14px;align-items:stretch;flex:1 1 0;min-height:0}\n"
"@media(max-width:1100px){.dgrid,.dgrid2{grid-template-columns:1fr;flex:none}.dash{height:auto}}\n"
".dcard{background:var(--panel);border:1px solid var(--line);border-radius:10px;padding:12px 14px;display:flex;flex-direction:column;min-height:0;overflow:hidden}\n"
".dgrid2 .dcard{min-height:0}\n"
".dct{display:flex;align-items:center;gap:7px;font-size:13.5px;font-weight:700;margin-bottom:10px}\n"
".dct::before{content:'';width:4px;height:13px;border-radius:2px;background:var(--accent)}\n"
".c2 .dct::before{background:var(--purple)}.c3 .dct::before{background:var(--bad)}\n"
".e1 .dct::before{background:var(--bad)}.e2 .dct::before{background:var(--cyan)}.e3 .dct::before{background:var(--purple)}\n"
".bigrow{display:flex;justify-content:space-around;align-items:center;text-align:center;flex:1 1 0;min-height:0;margin:0 0 10px}\n"
".bigm .bl{font-size:13px;color:var(--muted);margin-bottom:6px;font-weight:600}\n"
".bigm .bv{font-size:34px;font-weight:800;font-family:'Consolas',monospace}\n"
".bigm .dot{display:inline-block;width:7px;height:7px;border-radius:50%;background:var(--ok);margin-right:6px;vertical-align:middle;box-shadow:0 0 6px var(--ok)}\n"
".bigm .bu{font-size:14px;color:var(--muted);margin-left:3px}\n"
".ptabs{display:grid;grid-template-columns:1fr 1fr;gap:8px;flex:1 1 0;min-height:0}\n"
".ptab{background:var(--panel2);border-radius:8px;overflow:hidden;display:flex;flex-direction:column}\n"
".ptab .ph{background:#2a3441;color:var(--muted);font-size:12.5px;font-weight:700;padding:3px 10px}\n"
".ptab .pr{display:flex;justify-content:space-between;align-items:center;padding:1px 12px;font-size:21px;border-top:1px solid var(--line);flex:1;min-height:0}\n"
".ptab .pr .pk{color:var(--muted);font-size:12.5px;font-weight:700}.ptab .pr .pv{font-family:'Consolas',monospace;font-weight:700;color:var(--ok)}\n"
".pfwrap{display:grid;grid-template-columns:1fr 1fr;grid-template-rows:minmax(0,1fr);gap:12px;align-items:stretch;flex:1;min-height:0}\n"
".gauge{position:relative;width:112px;height:112px}.gauge svg{width:100%;height:100%;display:block}\n"
".pfwrap .gauge{width:100%;height:100%;min-height:112px}\n"
".gauge .gc{position:absolute;inset:0;display:flex;flex-direction:column;align-items:center;justify-content:center}\n"
".gauge .gv{font-size:clamp(19px,4vh,44px);font-weight:800;color:var(--bad);font-family:'Consolas',monospace}\n"
".gauge .gu{font-size:clamp(10px,1.6vh,16px);color:var(--muted)}.gauge .gl{font-size:clamp(11px,1.8vh,18px);color:var(--muted);margin-top:1px}.gauge .gs{font-size:clamp(10px,1.6vh,16px);color:var(--bad);font-weight:600;margin-top:1px}\n"
".pwrcol{display:flex;flex-direction:column;gap:5px;min-height:0}\n"
".pwrbox{background:var(--panel2);border-radius:7px;padding:4px 10px;display:flex;flex-direction:column;justify-content:space-between;flex:1;min-height:0}.pwrbox>span:last-child{align-self:flex-end}\n"
".pwrbox .wk{font-size:12px;color:var(--muted)}.pwrbox .wv{font-family:'Consolas',monospace;font-weight:800;font-size:clamp(14px,2.3vh,19px)}.pwrbox .wu{font-size:12px;color:var(--muted);margin-left:4px}\n"
".pwrbox.egy{border-left:3px solid var(--cyan);flex-direction:row;gap:10px;padding-left:9px;flex:0 0 auto;min-height:48px;margin-top:6px}.pwrbox.egy .wv{color:var(--cyan);font-size:clamp(13px,2vh,17px)}\n"
".pwrbox.egy .eh{flex:1 1 0;min-width:0;display:flex;flex-direction:column;justify-content:space-between}.pwrbox.egy .eh>span:last-child{align-self:flex-end;white-space:nowrap}\n"
".pwrbox.egy .eh+.eh{border-left:1px solid var(--line);padding-left:10px}\n"
".ut{font-size:11px;color:var(--muted);font-weight:600;margin:0 0 6px}\n"
".usec{flex:1 1 0;min-height:0;display:flex;flex-direction:column}.usec .ubox{flex:1;display:flex;flex-direction:column;justify-content:space-evenly}\n"
".ubar{display:flex;align-items:center;gap:12px}.ubar .uk{width:60px;font-size:13px;font-weight:600;color:var(--muted)}\n"
".ubar .utrack{flex:1;height:16px;background:var(--panel2);border-radius:8px;overflow:hidden}\n"
".ubar .ufill{height:100%;border-radius:8px;background:var(--ok)}.ubar .ufill.hot{background:var(--bad)}\n"
".ubar .uv{width:96px;text-align:right;font-family:'Consolas',monospace;font-size:26px;font-weight:700}.ubar .uv.g{color:var(--ok)}.ubar .uv.r{color:var(--bad)}\n"
".hsec{flex:1 1 0;min-height:0;margin-top:10px;border-top:1px solid var(--line);padding-top:6px;display:flex;flex-direction:column}\n"
".hgrid{display:grid;grid-template-columns:1fr 1fr 1fr;gap:8px;text-align:center;flex:1;align-items:center}\n"
".hcell .hv{font-family:'Consolas',monospace;font-weight:800;font-size:24px}.hcell .hl{font-size:12.5px;color:var(--muted);margin-top:3px;padding-top:3px;border-top:2px solid}\n"
".hcell:nth-child(1) .hv{color:var(--purple)}.hcell:nth-child(1) .hl{border-color:var(--purple)}\n"
".hcell:nth-child(2) .hv{color:var(--accent)}.hcell:nth-child(2) .hl{border-color:var(--accent)}\n"
".hcell:nth-child(3) .hv{color:var(--cyan)}.hcell:nth-child(3) .hl{border-color:var(--cyan)}\n"
".dbadge{font-size:11px;font-weight:800;color:var(--muted);background:var(--panel2);border-radius:10px;padding:1px 9px;margin-left:auto}.dbadge.hot{color:#fff;background:var(--bad)}\n"
".ebtn{margin-left:auto;font-size:10.5px;font-weight:600;color:var(--fg);background:var(--panel2);border:1px solid var(--line);border-radius:6px;padding:2px 8px;cursor:pointer}\n"
".ebtn+.ebtn{margin-left:8px}.ebtn:hover{border-color:var(--accent)}.ebtn:disabled{opacity:.45;cursor:not-allowed}\n"
".elist{flex:1;overflow:auto;min-height:0}\n"
".etbl{width:100%;border-collapse:collapse;font-size:11.5px}\n"
".etbl th{text-align:left;color:var(--muted);font-weight:600;padding:3px 6px;border-bottom:1px solid var(--line);position:sticky;top:0;background:var(--panel)}\n"
".etbl td{padding:3px 6px;border-bottom:1px solid var(--line)}.etbl .empty{color:var(--muted);text-align:center;padding:8px}\n"
".chchip{font-size:10px;font-weight:800;color:var(--cyan);background:rgba(34,211,238,.12);border-radius:5px;padding:1px 6px}\n"
".st{font-size:10px;font-weight:800;padding:1px 6px;border-radius:5px}.st.set{color:#fff;background:var(--bad)}.st.clr{color:var(--muted);background:var(--panel2)}\n"
".evt{font-size:11px;font-weight:700;padding:1px 7px;border-radius:5px;white-space:nowrap}\n"
".evt.sag{color:#fbbf24;background:rgba(251,191,36,.14)}.evt.swell{color:#f87171;background:rgba(248,113,113,.14)}\n"
".evt.tr{color:#a78bfa;background:rgba(167,139,250,.14)}.evt.oc{color:#22d3ee;background:rgba(34,211,238,.14)}.evt.intr{color:#fb7535;background:rgba(251,113,133,.14)}\n"
".esum{display:grid;grid-template-columns:repeat(3,1fr);gap:6px;margin-top:8px;border-top:1px solid var(--line);padding-top:8px}\n"
".esum .sb{background:var(--panel2);border-radius:7px;padding:4px 8px;display:flex;flex-direction:column;gap:1px}\n"
".esum .sb span{font-size:10.5px;color:var(--muted)}.esum .sb b{font-size:15px;font-weight:800;font-family:'Consolas',monospace}\n"
".ph{color:var(--muted)}\n"
".ph2{color:var(--muted);font-size:13px}\n"
".pgh{font-size:24px;font-weight:800;margin:4px 0 10px}\n"
/* Feeder: SV300 3채널 → 3열. 글자·색은 Channel 카드(.chcard/.ctbl)와 맞춤 (SV400 과 동일 스타일) */
/* [26/11/19] Feeder = SV900 Module/Feeder 형식: 위 Feeder Status 칸(1~MAX_CH) + 아래 선택 피더 Measurement·Energy.
   상태: On(초록)=평균전류>=시동전류(Simple 50021 cbStatus), Off(회색)=무부하/개방 — 경보 아님, Unregistered=미사용·미배정 */
/* [26/11/19] 한 화면(스크롤 없이) 배치: 여백·상태 칸 높이 축소, 아래는 [Measurement | Energy+Phase] */
"#p-feeder .pgh{font-size:20px;margin:2px 12px 8px 0;display:inline-block;vertical-align:middle}#p-feeder .dstatus{display:inline-flex;vertical-align:middle;margin:0 0 6px}\n"
".fcard{background:var(--panel);border:1px solid var(--line);border-radius:12px;padding:10px 14px;display:flex;flex-direction:column;min-width:0}\n"
".fct{display:flex;align-items:center;gap:8px;font-size:14px;font-weight:700;margin-bottom:8px}.fct::before{content:'';width:4px;height:16px;border-radius:9999px;background:#3b82f6}\n"
".fleg{margin-left:auto;display:flex;gap:12px;font-size:12px;font-weight:500;color:var(--muted)}.fleg i{display:inline-block;width:8px;height:8px;border-radius:50%;margin-right:4px}\n"
".fleg i.on{background:var(--ok)}.fleg i.off{background:#9ca3af}.fleg i.un{background:var(--line)}\n"
".fsg{display:grid;grid-template-columns:repeat(9,minmax(0,1fr));gap:8px}@media(max-width:900px){.fsg{grid-template-columns:repeat(3,minmax(0,1fr))}}\n"
".fsb{border:1.5px solid var(--line);border-radius:8px;padding:4px 4px;text-align:center;cursor:pointer;color:var(--muted);line-height:1.25}.fsb b{display:block;font-size:14px}.fsb span{font-size:10px;font-weight:600}\n"
".fsb.on{border-color:var(--ok);color:var(--ok)}.fsb.off{border-color:#9ca3af;color:#9ca3af}.fsb.un{opacity:.45;cursor:default}.fsb.sel{box-shadow:0 0 0 2px var(--accent)}\n"
".fsel{display:flex;align-items:center;gap:8px;margin-top:8px;padding-top:7px;border-top:1px solid var(--line);font-size:11px;font-weight:700;letter-spacing:.05em;color:var(--muted);min-height:22px}\n"
/* Measurement 카드는 오른쪽 열(Energy+Phase) 높이에 맞춰 늘고, 표 행이 그 높이를 고르게 나눠 쓴다 */
".fdet{display:grid;grid-template-columns:minmax(0,1.1fr) minmax(0,1fr);gap:12px;margin-top:12px;align-items:stretch}@media(max-width:1100px){.fdet{grid-template-columns:1fr}}\n"
".fcol{display:flex;flex-direction:column;gap:12px;min-width:0}.fmc #fmeas{flex:1}.fmc .ftbl{height:100%;margin:0}\n"
".egyg{display:grid;grid-template-columns:repeat(3,minmax(0,1fr));gap:10px}@media(max-width:700px){.egyg{grid-template-columns:1fr}}\n"
".egyb{background:var(--panel2);border-radius:8px;padding:10px 12px}.egyb h4{margin:0 0 8px;padding-bottom:6px;border-bottom:1px solid var(--line);font-size:11.5px;letter-spacing:.05em;text-transform:uppercase;color:var(--muted)}\n"
".egyb .r{display:flex;justify-content:space-between;gap:8px;padding:4px 0;font-size:12.5px;color:var(--muted)}.egyb .r b{font-family:'Consolas',monospace;color:var(--fg)}\n"
/* Phase 카드: SV900 형식 벡터도만(가운데 정렬) */
".ph9w{display:flex;justify-content:center}.ph9{width:100%;max-width:260px;height:auto;display:block}\n"
/* 낮은 화면(노트북 1366x768 등): 표 행·카드 여백·벡터도를 더 줄여 스크롤 없이 한 화면 */
"@media(max-height:800px){#p-feeder .fcard{padding:8px 12px}#p-feeder .fct{margin-bottom:5px}#p-feeder .fsb{padding:2px 4px}#p-feeder .fsel{margin-top:6px;padding-top:5px}\n"
" #p-feeder .fdet,#p-feeder .fcol{gap:8px}#p-feeder .fdet{margin-top:8px}#p-feeder .ftbl{font-size:12px}#p-feeder .ftbl th,#p-feeder .ftbl td{padding:3px 6px}\n"
" .egyb{padding:6px 10px}.egyb h4{margin-bottom:4px;padding-bottom:4px}.egyb .r{padding:2px 0}.ph9{max-width:200px}}\n"
".wb{font-size:11px;font-weight:700;color:var(--accent);background:var(--panel2);border-radius:6px;padding:2px 8px}\n"
".ftbl{width:100%;border-collapse:collapse;font-size:12.5px;margin-bottom:10px;table-layout:fixed}\n"
".ftbl th,.ftbl td{padding:5px 6px;text-align:right;border-bottom:1px solid var(--line)}\n"
".ftbl th{color:var(--muted);font-weight:600;font-size:11px}\n"
".ftbl td{font-family:'Consolas',monospace}\n"
".ftbl td.pk,.ftbl th:first-child{text-align:left;color:var(--muted);font-family:inherit;width:30%}.ftbl td.pk small{font-size:10.5px}\n"
/* IO 페이지: 글자·두께는 Channel 표(.ctbl)와 맞춤 (SV400 과 동일) */
"#p-io .pgh{font-size:22px;margin:4px 0 10px}#d-iom .hsub{margin:6px 0 4px}\n"
"#d-iom .ctbl.hsm th{font-size:11px;padding:5px 6px}\n"
"#d-iom .ctbl.hsm td{font-size:12.5px;padding:5px 6px}\n"
"#d-iom .ctbl.hsm select,#d-iom .ctbl.hsm input{font-size:12.5px}\n"
".chgrid{display:grid;grid-template-columns:repeat(3,1fr);gap:14px}\n"
"@media(max-width:1000px){.chgrid{grid-template-columns:1fr}}\n"
".chcard{background:var(--panel);border:1px solid var(--line);border-radius:12px;padding:14px 16px;min-width:0}\n"
".chh{font-size:14px;font-weight:700;color:var(--accent);margin-bottom:10px}\n"
".ctbl{width:100%;border-collapse:collapse;font-size:12.5px}\n"
".ctbl th,.ctbl td{padding:5px 6px;text-align:right;border-bottom:1px solid var(--line)}\n"
".ctbl th{color:var(--muted);font-weight:600;font-size:11px}\n"
".ctbl td{font-family:'Consolas',monospace}\n"
".ctbl td.rk,.ctbl th:first-child{text-align:left;color:var(--muted);font-family:inherit}\n"
".ctbl .ts{font-size:9px;color:var(--muted)}\n"
".ctbl .empty{text-align:center;color:var(--muted)}\n"
/* [METER] 데이터 유무와 무관하게 3채널 카드 높이 동일하게 — 고정 레이아웃(값 폭에 라벨이 눌려 줄바꿈→카드 커짐/리플로우 방지) */
".mtbl{table-layout:fixed}\n"
".mtbl th:first-child,.mtbl td:first-child{width:40%}\n"
".mtbl td.rk{white-space:nowrap;overflow:hidden;text-overflow:ellipsis}\n"
".cmeta{margin-top:8px;font-size:11px;color:var(--muted);font-family:'Consolas',monospace}\n"
".hsub{font-size:11px;color:var(--muted);font-weight:700;margin:10px 0 4px}\n"
".ctbl.hsm td,.ctbl.hsm th{padding:3px 5px;font-size:11px}\n"
".hcv{width:100%;height:180px;display:block}\n"
/* [26/11/20] SV900 Harmonics: 상 제목, Table|Chart 붙은 버튼, 표 가로 분할 */
".hph{font-size:14px;font-weight:700;margin:14px 0 4px}.hph small{font-size:11px;font-weight:400;color:var(--muted)}\n"
".chh:has(.rwk){display:flex;align-items:center;gap:8px}.rwk{margin-left:auto}.rwk .btn{padding:4px 12px;font-size:12px}.hvsw{display:inline-flex}.hvsw .btn{border-radius:0;margin:0}.hvsw .btn:first-child{border-radius:8px 0 0 8px}.hvsw .btn:last-child{border-radius:0 8px 8px 0;margin-left:-1px}\n"
".htw{display:flex;flex-wrap:wrap;gap:10px;align-items:flex-start}.htw table{flex:1 1 170px;min-width:0}\n"
".pgctl{display:flex;gap:6px;flex-wrap:wrap;margin:2px 0 10px}.pgctl .btn{padding:3px 9px;font-size:12px}\n"
/* [26/11/19] 이력 표: 카드 안 스크롤(끝까지 내리면 다음 50건), 머리행 고정 */
".evmeta{display:flex;align-items:center;gap:8px;margin:2px 0 8px;min-height:24px}.evbtn{margin-left:auto;display:flex;gap:6px}.evbtn .btn{padding:3px 9px;font-size:12px}\n"
".evbox{max-height:calc(100vh - 300px);min-height:160px;overflow:auto}.evbox th{position:sticky;top:0;background:var(--panel)}\n"
".dmcv{width:100%;height:200px;display:block}\n"
".wcv{width:100%;height:260px;display:block;margin-bottom:6px}\n"
/* [26/11/20] SV900 Waveform 범례(테두리 상자 + 상 이름) */
".wlg{display:flex;justify-content:center;gap:14px;font-size:11px;color:var(--muted);margin:4px 0 2px}.wlg i{display:inline-block;width:40px;height:11px;border:2px solid;border-radius:2px;margin-right:5px;vertical-align:-2px}\n"
".itcv{width:100%;height:240px;display:block}\n"
".enb{font-size:10px;font-weight:700;padding:1px 6px;border-radius:5px}\n"
".enb.pass{color:#06281a;background:var(--ok)}.enb.fail{color:#fff;background:var(--bad)}.enb.info{color:var(--muted);background:var(--panel2)}\n"
".mmtbl td.mk{color:var(--muted);font-size:10px;text-align:left}\n"
".mmtbl td.rk{border-right:1px solid var(--line)}\n"
".stub{color:var(--muted);padding:30px 4px}\n"
".gp-head{display:flex;align-items:center;gap:12px;margin:4px 0 10px}\n"
".gp-head h1{font-size:22px;font-weight:800;margin:0}\n"
".gp-actions{margin-left:auto;display:flex;gap:10px;align-items:center}\n"
".gp-tabs{display:flex;gap:2px;border-bottom:1px solid var(--line);margin-bottom:16px;flex-wrap:wrap}\n"
".gp-tab{padding:10px 14px;color:var(--muted);border-bottom:2px solid transparent;cursor:pointer;font-size:14px}\n"
".gp-tab:hover{color:var(--fg)}.gp-tab.on{color:var(--accent);border-bottom-color:var(--accent);font-weight:700}\n"
/* [26/11/19] Configuration 세부 탭(2단): 밑줄 대신 작은 알약 형태 */
".gp-sub{border-bottom:none;gap:6px;margin:-6px 0 14px}.gp-sub .gp-tab{padding:5px 12px;font-size:13px;border:1px solid var(--line);border-radius:8px}.gp-sub .gp-tab.on{background:var(--panel2);border-color:var(--accent);font-weight:600}\n"
/* [26/11/19] Administration System 버튼 — SV900: 높이 44px·아이콘 20px+글자. 다크=밝은 바탕(violet/pink-100), 라이트=진한 바탕(-900) */
".sysbtns{display:flex;gap:10px;flex-wrap:wrap;margin:2px 0 12px}\n"
".sysb{display:inline-flex;align-items:center;gap:8px;height:44px;padding:0 20px;border:0;border-radius:8px;font-size:12px;font-weight:600;cursor:pointer}.sysb svg{width:20px;height:20px;fill:none;stroke:currentColor;stroke-linecap:round;stroke-linejoin:round}.sysb:disabled{opacity:.45;cursor:not-allowed}\n"
".sysb.fr{background:#E6E1FF;color:#4634B1}.sysb.rb{background:#FCE7F3;color:#9D174D}.sysb.fr:hover:not(:disabled),.sysb.rb:hover:not(:disabled){background:#fff}\n"
"html[data-theme=light] .sysb.fr{background:#2F227C;color:#fff}html[data-theme=light] .sysb.fr:hover:not(:disabled){background:#4634B1}html[data-theme=light] .sysb.rb{background:#831843;color:#fff}html[data-theme=light] .sysb.rb:hover:not(:disabled){background:#9D174D}\n"
/* [26/11/19] SV900 General 설정: 1열(<768) / 2열(768~1279) / 4열(>=1280) */
".setgrid{display:grid;grid-template-columns:repeat(4,minmax(0,1fr));gap:20px;align-items:start}\n"
"@media(max-width:1279px){.setgrid{grid-template-columns:repeat(2,minmax(0,1fr))}}\n"
"@media(max-width:767px){.setgrid{grid-template-columns:1fr}}\n"
/* [26/11/20] Administration 4열 — Set Time 은 라벨 / 입력(전체폭) / [PC Time][⏰ Set Time] 세 줄로 접어 좁은 카드에도 맞춤 */
".srow.tsr{flex-direction:column;align-items:stretch;gap:8px}.srow.tsr .tsin{width:100%;box-sizing:border-box;font-family:'Consolas',monospace}\n"
".tsbtns{display:flex;gap:8px;justify-content:flex-end}.tsbtn{display:inline-flex;align-items:center;gap:6px}.tsbtn svg,.tbtn svg.ck{width:16px;height:16px;fill:none;stroke:currentColor;stroke-width:2;stroke-linecap:round;stroke-linejoin:round}\n"
/* [26/11/20] Administration 같은 줄 카드 높이 맞춤(stretch). System Status 2열 타일: 이름(작게) 위, 값(고정폭) 아래 */
".setgrid.adm>.setcard{align-self:stretch}\n"
".sstg{display:grid;grid-template-columns:repeat(2,minmax(0,1fr));gap:8px}.sstg>div{background:var(--panel2);border-radius:6px;padding:7px 9px;min-width:0}\n"
".sstg .sk{display:block;font-size:11px;color:var(--muted);white-space:nowrap;overflow:hidden;text-overflow:ellipsis}.sstg .sv{display:block;font-family:'Consolas',monospace;font-size:14px;margin-top:2px}\n"
/* [26/11/20] 상단바 시계 팝오버(SV900): DEVICE TIME + 새로고침 + Set Time(PC 시각) */
".tpop{position:relative}.tpbox{display:none;position:absolute;right:0;top:40px;z-index:50;width:250px;background:var(--panel);border:1px solid var(--line);border-radius:8px;padding:14px;box-shadow:0 8px 24px rgba(0,0,0,.25)}.tpop.open .tpbox{display:block}\n"
".tpbox .tph{display:flex;align-items:center;justify-content:space-between;font-size:11px;font-weight:600;letter-spacing:.05em;color:var(--muted)}.tpbox .tpt{font-family:'Consolas',monospace;font-size:17px;margin:8px 0 4px}.tpbox .tpz{font-size:11px;color:var(--muted);margin-bottom:12px}.tpbox .btn{width:100%;justify-content:center}\n"
/* [26/11/19] 카드·소제목 — SV900: 둥근 8px 카드, 제목 = 파란 세로막대(4x16) + 대문자 작은 글씨, 그룹 = 하늘색 막대 */
".setcard{background:var(--panel);border:1px solid var(--line);border-radius:8px;padding:16px;box-shadow:0 1px 2px rgba(0,0,0,.05)}\n"
".setcard h3{display:flex;align-items:center;gap:8px;font-size:12px;font-weight:600;text-transform:uppercase;letter-spacing:.05em;color:var(--fg);padding:0;margin:0 0 12px}\n"
".setcard h3::before,.sgrp::before{content:'';width:4px;height:16px;border-radius:9999px;background:#3b82f6;flex-shrink:0}\n"
".srow{display:flex;justify-content:space-between;align-items:center;gap:10px;padding:8px 0;font-size:13px;border-bottom:1px solid var(--line)}\n"
".srow:last-child{border-bottom:none}.srow .sk{color:var(--muted)}\n"
".sgrp{display:flex;align-items:center;gap:8px;font-size:12px;font-weight:600;text-transform:uppercase;letter-spacing:.05em;color:var(--fg);padding:0;margin:16px 0 8px}\n"
".sgrp::before{background:#67bfff}\n"
".setcard h3+.sgrp{margin-top:0}\n"
/* [26/11/20] Configuration General 카드 — SV900 형식: 위 강조선(--gc), 머리 = 색 아이콘 칸 + 16px 제목 + 구분선,
   라벨 밝게, 2열 묶음(.spair), 토글은 작은 스위치(켜짐 violet, 글자 숨김 — 변경 표시는 주황 테두리) */
".setcard.gc{border-top:2px solid var(--gc);padding-top:12px}\n"
/* 아랫줄 넓은 카드(Device Information·Remote Link): 2칸 폭, 같은 줄 높이로 늘림. 1열 화면에서는 1칸 */
/* 윗줄 카드(Metering·Communication·MQTT·SNMP)도 같은 줄에서 가장 높은 카드 높이로 늘려 맞춤 */
".setcard.gc{align-self:stretch}.setcard.gwide{grid-column:span 2;align-self:stretch}@media(max-width:767px){.setcard.gwide{grid-column:auto}}\n"
/* Remote Link 본문은 줄 높이 계산에서 빠짐(contain:size) → 줄 높이 = Device Information, 넘치면 카드 안 스크롤. 1열 화면은 원래 높이 */
"#rlCard{display:flex;flex-direction:column}.rlbody{flex:1 1 auto;min-height:0;overflow:auto;contain:size}@media(max-width:767px){.rlbody{contain:none}}\n"
/* [26/11/20] Device Information 항목 2열, Remote Link 본문 2열(왼쪽 On/Off·설명 | 오른쪽 로그인 기록) */
".gcols{display:grid;grid-template-columns:minmax(0,1fr) minmax(0,1fr);gap:0 28px}\n"
".rlbody{display:grid;grid-template-columns:minmax(0,1fr) minmax(0,1.7fr);gap:0 20px;align-items:start}.rlR{border-left:1px solid var(--line);padding-left:20px}\n"
"@media(max-width:767px){.rlbody{grid-template-columns:1fr}.rlR{border-left:0;padding-left:0}}\n"
".rlsum{margin-left:auto;font-size:11.5px;font-weight:500;color:var(--muted)}.rlbody .settbl th,.rlbody .settbl td{padding:3px 8px;font-size:12px}.rlbody .setnote{margin:4px 2px;font-size:11.5px}.rlbody .srow{padding:2px 0}\n"
".setcard.gc h3{font-size:16px;font-weight:700;text-transform:none;letter-spacing:0;gap:10px;padding:0 0 12px;margin:0 0 12px;border-bottom:1px solid var(--line)}.setcard.gc h3::before{display:none}\n"
".gci{width:30px;height:30px;border-radius:8px;display:inline-flex;align-items:center;justify-content:center;background:color-mix(in srgb,var(--gc) 18%,transparent);flex-shrink:0}\n"
".gci svg{width:18px;height:18px;fill:none;stroke:var(--gc);stroke-width:1.8;stroke-linecap:round;stroke-linejoin:round}\n"
"#setBody .gc .srow .sk{color:var(--fg);font-weight:600}.spair{display:grid;grid-template-columns:minmax(0,1fr) minmax(0,1fr);gap:0 12px}\n"
"#setBody .gc .srow button.tog{width:auto;padding:0;border:0;background:none}#setBody .gc .srow button.tog .txt{display:none}\n"
"#setBody .gc .srow button.tog .knob{width:36px;height:20px;border-radius:10px}#setBody .gc .srow button.tog .knob::after{top:2px;left:2px;width:16px;height:16px}\n"
"#setBody .gc .srow button.tog.on .knob{background:#8470FF}#setBody .gc .srow button.tog.on .knob::after{transform:translateX(16px)}#setBody .gc .srow button.tog.chg .knob{box-shadow:0 0 0 2px var(--warn)}\n"
".srow .sv{font-family:'Consolas',monospace}\n"
".srow input,.srow select{width:160px;margin:0;padding:6px 8px;font-size:13px}\n"
".srow input[type=checkbox]{width:auto}\n"
/* [26/11/19] Settings(#setBody) 입력·선택 행 — SV900: 라벨 위, 입력 아래(칸 전체), 행 구분선 없음.
   토글·읽기전용 값 행은 한 줄 유지. :has 미지원 브라우저는 종전 한 줄 배치로 보임 */
"#setBody .srow{border-bottom:none;padding:6px 0}\n"
"#setBody .srow:has(>input:not([type=checkbox])),#setBody .srow:has(>select),#setBody .srow:has(>span>input:not([type=checkbox])),#setBody .srow:has(>span>select){flex-direction:column;align-items:stretch;gap:6px}\n"
"#setBody .srow:has(>input:not([type=checkbox])) .sk,#setBody .srow:has(>select) .sk,#setBody .srow:has(>span>input:not([type=checkbox])) .sk,#setBody .srow:has(>span>select) .sk{font-weight:500}\n"
"#setBody .srow>input:not([type=checkbox]),#setBody .srow>select,#setBody .srow>span>input:not([type=checkbox]),#setBody .srow>span>select{width:100%}\n"
"/* 0/1 항목 토글 버튼(gems3500_keil5 web/app.js fieldTog 참조) */\n"
".srow button.tog{display:flex;align-items:center;gap:9px;width:160px;padding:5px 9px;margin:0;box-sizing:border-box;border:1px solid var(--line);border-radius:5px;background:var(--panel2);color:var(--muted);font-family:'Consolas',monospace;font-size:11.5px;font-weight:700;letter-spacing:.5px;cursor:pointer;text-align:left}\n"
".srow button.tog .knob{width:28px;height:15px;border-radius:8px;flex:0 0 auto;background:#4b5a6b;position:relative;transition:background .15s}\n"
".srow button.tog .knob::after{content:'';position:absolute;top:2px;left:2px;width:11px;height:11px;border-radius:50%;background:#fff;transition:transform .15s}\n"
".srow button.tog:hover{border-color:var(--accent)}\n"
".srow button.tog.on{background:rgba(34,197,94,.12);color:var(--ok);border-color:var(--ok)}\n"
".srow button.tog.on .knob{background:var(--ok)}.srow button.tog.on .knob::after{transform:translateX(13px)}\n"
".srow button.tog:disabled{opacity:.5;cursor:not-allowed}.srow button.tog:disabled:hover{border-color:var(--line)}\n"
".srow input:disabled,.srow select:disabled{opacity:.5;cursor:not-allowed}\n"
".srow button.tog.chg{border-color:var(--warn)}\n"
"/* PT/CT 설정 표: 행=번호, 열=필드 */\n"
".settbl-wrap{width:100%;overflow-x:auto}\n"
".settbl{width:100%;border-collapse:collapse;font-size:13px}\n"
".settbl th{background:var(--panel);color:var(--muted);font-weight:600;font-size:11px;text-align:left;padding:9px 10px;border-bottom:1px solid var(--line);white-space:nowrap}\n"
".settbl td{padding:6px 10px;border-bottom:1px solid var(--line)}\n"
".settbl td.rk{font-weight:700;white-space:nowrap}\n"
".settbl input,.settbl select{width:100%;margin:0;padding:6px 8px;font-size:13px;box-sizing:border-box}\n"
".srow .chg{border-color:var(--warn)}\n"
".rtag{font-size:10px;background:var(--panel2);color:var(--muted);padding:1px 6px;border-radius:5px;margin-left:6px}\n"
".setnote{color:var(--muted);font-size:12px;margin:12px 2px}\n"
".atbl{width:100%;border-collapse:collapse;font-size:12px}\n"
".atbl th,.atbl td{padding:4px 6px;border-bottom:1px solid var(--line);text-align:center}\n"
".atbl th{color:var(--muted);font-weight:600}\n"
".atbl tr.aoff{opacity:.45}.atbl tr.aoff:hover,.atbl tr.aoff:focus-within{opacity:1}\n"
".atbl input,.atbl select{width:100%;min-width:54px;margin:0;padding:3px 4px;font-size:12px}\n"
".atbl select.awide{min-width:120px}\n"
".atbl .chg{border-color:var(--warn)}\n"
"</style></head><body>\n"
/* ---------- login view ---------- */
"<div id='v-login'>\n"
" <div class='card login'>\n"
"  <h1>SV300 Web</h1><p class='sub'>Sign in</p>\n"
"  <div class='alert err' id='lerr' style='display:none'></div>\n"
"  <form id='loginForm'>\n"
"   <label>Username<input name='u' id='li-u' autofocus autocomplete='username' required></label>\n"
"   <label>Password<input name='p' id='li-p' type='password' autocomplete='current-password' required></label>\n"
"   <button class='btn primary' type='submit' style='width:100%'>Login</button>\n"
"  </form>\n"
"  <p class='hint'>Admin (settings): <b>ntek</b> &middot; Viewer (read-only): <b>sv300</b></p>\n"
" </div>\n"
"</div>\n"
/* ---------- app view ---------- */
"<div id='v-app' style='display:none'>\n"
" <div class='layout'>\n"
"  <aside class='sidebar'>\n"
/* [26/11/18] 메뉴 아이콘: 이모지 → 선형 SVG(SV900 화면 기준, Lucide 계열 24×24 stroke). 한 번 정의(symbol) 후 <use>로 재사용 */
"   <svg width='0' height='0' style='position:absolute'>\n"
"    <symbol id='i-dash' viewBox='0 0 24 24'><path d='m12 14 4-4'/><path d='M3.34 19a10 10 0 1 1 17.32 0'/></symbol>\n"
"    <symbol id='i-feeder' viewBox='0 0 24 24'><path d='M18 20V10M12 20V4M6 20v-6'/></symbol>\n"
"    <symbol id='i-meter' viewBox='0 0 24 24'><path d='M3 3v16a2 2 0 0 0 2 2h16'/><path d='m19 9-5 5-4-4-3 3'/></symbol>\n"
"    <symbol id='i-pq' viewBox='0 0 24 24'><path d='M22 12h-4l-3 9L9 3l-3 9H2'/></symbol>\n"
"    <symbol id='i-evt' viewBox='0 0 24 24'><path d='M6 8a6 6 0 0 1 12 0c0 7 3 9 3 9H3s3-2 3-9'/><path d='M10.3 21a1.94 1.94 0 0 0 3.4 0'/></symbol>\n"
"    <symbol id='i-rpt' viewBox='0 0 24 24'><path d='M15 2H6a2 2 0 0 0-2 2v16a2 2 0 0 0 2 2h12a2 2 0 0 0 2-2V7Z'/><path d='M14 2v4a2 2 0 0 0 2 2h4'/><path d='M16 13H8M16 17H8M10 9H8'/></symbol>\n"
"    <symbol id='i-io' viewBox='0 0 24 24'><rect x='3' y='3' width='7' height='7' rx='1'/><rect x='14' y='3' width='7' height='7' rx='1'/><rect x='14' y='14' width='7' height='7' rx='1'/><rect x='3' y='14' width='7' height='7' rx='1'/></symbol>\n"
"    <symbol id='i-setup' viewBox='0 0 24 24'><path d='M12.22 2h-.44a2 2 0 0 0-2 2v.18a2 2 0 0 1-1 1.73l-.43.25a2 2 0 0 1-2 0l-.15-.08a2 2 0 0 0-2.73.73l-.22.38a2 2 0 0 0 .73 2.73l.15.1a2 2 0 0 1 1 1.72v.51a2 2 0 0 1-1 1.74l-.15.09a2 2 0 0 0-.73 2.73l.22.38a2 2 0 0 0 2.73.73l.15-.08a2 2 0 0 1 2 0l.43.25a2 2 0 0 1 1 1.73V20a2 2 0 0 0 2 2h.44a2 2 0 0 0 2-2v-.18a2 2 0 0 1 1-1.73l.43-.25a2 2 0 0 1 2 0l.15.08a2 2 0 0 0 2.73-.73l.22-.39a2 2 0 0 0-.73-2.73l-.15-.08a2 2 0 0 1-1-1.74v-.5a2 2 0 0 1 1-1.74l.15-.09a2 2 0 0 0 .73-2.73l-.22-.38a2 2 0 0 0-2.73-.73l-.15.08a2 2 0 0 1-2 0l-.43-.25a2 2 0 0 1-1-1.73V4a2 2 0 0 0-2-2z'/><circle cx='12' cy='12' r='3'/></symbol>\n"
/* [26/11/20] Configuration General 카드 머리 아이콘(SV900 형식): wifi=Communication, server=SNMP, link=Remote Link */
"    <symbol id='i-wifi' viewBox='0 0 24 24'><path d='M5 12.55a11 11 0 0 1 14.08 0'/><path d='M1.42 9a16 16 0 0 1 21.16 0'/><path d='M8.53 16.11a6 6 0 0 1 6.95 0'/><path d='M12 20h.01'/></symbol>\n"
"    <symbol id='i-server' viewBox='0 0 24 24'><rect x='2' y='2' width='20' height='8' rx='2'/><rect x='2' y='14' width='20' height='8' rx='2'/><path d='M6 6h.01M6 18h.01'/></symbol>\n"
"    <symbol id='i-link' viewBox='0 0 24 24'><path d='M10 13a5 5 0 0 0 7.54.54l3-3a5 5 0 0 0-7.07-7.07l-1.72 1.71'/><path d='M14 11a5 5 0 0 0-7.54-.54l-3 3a5 5 0 0 0 7.07 7.07l1.71-1.71'/></symbol>\n"
"    <symbol id='i-admin' viewBox='0 0 24 24'><path d='M21 4h-7M10 4H3M21 12h-9M8 12H3M21 20h-5M12 20H3M14 2v4M8 10v4M16 18v4'/></symbol>\n"
"   </svg>\n"
/* [26/11/19] 사이드바 맨 위 로고(SV900 형식) — 업로드 로고가 없으면 글자 'SV300'. logoSet()이 채운다 */
"   <div class='sbrand' id='sbrand'><span class='sbtxt'>SV300</span></div>\n"
"   <a class='sitem active' id='si-dash' onclick=\"go('dash')\"><svg class='ico'><use href='#i-dash'/></svg>Dashboard</a>\n"
/* [26/11/19] 종전 'Channel' 한 메뉴(탭 10개) → SV900 메뉴 구성으로 분리. 화면은 같은 p-channel 을 쓰고 메뉴별 탭 묶음만 다르게 보인다(CHG) */
"   <a class='sitem' id='si-feeder' onclick=\"go('feeder')\"><svg class='ico'><use href='#i-meter'/></svg>Feeder</a>\n"
"   <a class='sitem' id='si-meter' onclick=\"go('channel','meter')\"><svg class='ico'><use href='#i-feeder'/></svg>Meter</a>\n"
"   <a class='sitem' id='si-pq' onclick=\"go('channel','pq')\"><svg class='ico'><use href='#i-pq'/></svg>Power Quality</a>\n"
"   <a class='sitem' id='si-evt' onclick=\"go('channel','evt')\"><svg class='ico'><use href='#i-evt'/></svg>Alarm/Event</a>\n"
"   <a class='sitem' id='si-rpt' onclick=\"go('channel','rpt')\"><svg class='ico'><use href='#i-rpt'/></svg>Report</a>\n"
"   <a class='sitem' id='si-io' onclick=\"go('io')\"><svg class='ico'><use href='#i-io'/></svg>IO</a>\n"
/* [26/11/19] SV900 구성: Main Setting·Channel Setting → Configuration(General/Meter/Feeder), Maintenance → Administration */
"   <a class='sitem' id='si-setup' onclick=\"go('setup','general')\"><svg class='ico'><use href='#i-setup'/></svg>Configuration</a>\n"
"   <a class='sitem' id='si-maint' onclick=\"go('maint')\"><svg class='ico'><use href='#i-admin'/></svg>Administration</a>\n"
"   <div class='poll-toggle'><label><input type='checkbox' id='pollToggle' checked style='width:auto;margin:0'> Live polling <span class='poll-state' id='pollState'>ON</span></label></div>\n"
"  </aside>\n"
/* [26/11/19] SV900 레이아웃: 사이드바가 왼쪽 전체 높이, 상단바는 사이드바 오른쪽 열(.mainc) 위에만 */
"  <div class='mainc'>\n"
"   <header class='topbar'>\n"
/* [26/11/18] 상단 탭 메뉴 제거(사이드바와 중복) → SV900처럼 현재 페이지 이름 표시. go()가 갱신 */
"  <div class='crumb'><svg viewBox='0 0 24 24'><path d='M12 2a7 7 0 0 0-7 7c0 5.25 7 13 7 13s7-7.75 7-13a7 7 0 0 0-7-7zm0 9.5A2.5 2.5 0 1 1 12 6.5a2.5 2.5 0 0 1 0 5z'/></svg>SV300 <span>/</span> <b id='crumb'>Dashboard</b></div>\n"
"  <div class='status'>\n"
"   <span class='clock' id='clock'>-</span>\n"
/* [26/11/20] 시계 아이콘 → DEVICE TIME 팝오버(SV900). Set Time 은 PC 시각(UTC epoch)을 7788 에 기록 */
"   <span class='tpop' id='tpop'><button class='tbtn' onclick='tpToggle(event)' title='Device Time'><svg class='ck' viewBox='0 0 24 24'><circle cx='12' cy='12' r='9'/><path d='M12 7v5l3 2'/></svg></button>\n"
"    <div class='tpbox' onclick='event.stopPropagation()'><div class='tph'>DEVICE TIME<button class='tbtn' style='width:26px;height:26px' onclick='tpRef()' title='Refresh'><svg class='ck' viewBox='0 0 24 24'><path d='M21 12a9 9 0 1 1-2.64-6.36L21 8'/><path d='M21 3v5h-5'/></svg></button></div>\n"
"     <div class='tpt' id='tpT'>-</div><div class='tpz' id='tpZ'>-</div><button class='btn primary tsbtn' id='tpSet' style='width:100%;justify-content:center' onclick='tpSet()'><svg viewBox='0 0 24 24'><circle cx='12' cy='12' r='9'/><path d='M12 7v5l3 2'/></svg>Set Time (PC)</button></div></span>\n"
"   <button class='tbtn' id='themeBtn' onclick='toggleTheme()' title='Light / Dark'></button>\n"
"   <span class='avatar'><svg viewBox='0 0 24 24'><circle cx='12' cy='9' r='4'/><path d='M4 21a8 8 0 0 1 16 0z'/></svg><span class='role' id='role'>-</span></span>\n"
"   <button class='tbtn' onclick='logout()' title='Logout'><svg viewBox='0 0 24 24' width='17' height='17' fill='none' stroke='currentColor' stroke-width='1.8' stroke-linecap='round' stroke-linejoin='round'><path d='M9 21H5a2 2 0 0 1-2-2V5a2 2 0 0 1 2-2h4M16 17l5-5-5-5M21 12H9'/></svg></button>\n"
"  </div>\n"
"   </header>\n"
"  <main class='container'>\n"
/* dashboard page */
"   <div id='p-dash' class='dash'>\n"
"    <div class='dhead'><h1 id='dtitle'>Dashboard - CH1</h1><div class='dchs'><button class='dchb on' id='dch1' onclick='dSel(1)'>CH1</button><button class='dchb' id='dch2' onclick='dSel(2)'>CH2</button><button class='dchb' id='dch3' onclick='dSel(3)'>CH3</button></div></div>\n"
"    <div class='dstatus'><span id='dstat' class='on'>&#9679; live &#8635; 1s</span><span id='dmeas' class='dmeas'>Measured: -</span></div>\n"
"    <div class='dgrid'>\n"
"     <div class='dcard c1'><div class='dct'>Voltage / Current / Frequency</div>\n"
"      <div class='bigrow'>\n"
"       <div class='bigm'><div class='bl'><span class='dot'></span>Avg Voltage</div><div class='bv'><span id='d-vavg'>-</span><span class='bu'>V</span></div></div>\n"
"       <div class='bigm'><div class='bl'><span class='dot'></span>Avg Current</div><div class='bv'><span id='d-iavg'>-</span><span class='bu'>A</span></div></div>\n"
"       <div class='bigm'><div class='bl'><span class='dot'></span>Frequency</div><div class='bv'><span id='d-freq'>-</span><span class='bu'>Hz</span></div></div>\n"
"      </div>\n"
"      <div class='ptabs'>\n"
"       <div class='ptab'><div class='ph'>Voltage</div><div class='pr'><span class='pk'>L1</span><span class='pv' id='d-u1'>-</span></div><div class='pr'><span class='pk'>L2</span><span class='pv' id='d-u2'>-</span></div><div class='pr'><span class='pk'>L3</span><span class='pv' id='d-u3'>-</span></div></div>\n"
"       <div class='ptab'><div class='ph'>Current</div><div class='pr'><span class='pk'>L1</span><span class='pv' id='d-i1'>-</span></div><div class='pr'><span class='pk'>L2</span><span class='pv' id='d-i2'>-</span></div><div class='pr'><span class='pk'>L3</span><span class='pv' id='d-i3'>-</span></div></div>\n"
"      </div>\n"
"     </div>\n"
"     <div class='dcard c2'><div class='dct'>Power Factor &middot; Power &middot; Energy</div>\n"
"      <div class='pfwrap'>\n"
"       <div class='gauge'><svg width='140' height='140' viewBox='0 0 140 140'>\n"
"        <circle class='gtrack' cx='70' cy='70' r='60' fill='none' stroke='#222c38' stroke-width='12'></circle>\n"
"        <circle id='pfArc' cx='70' cy='70' r='60' fill='none' stroke='#ef4444' stroke-width='12' stroke-linecap='round' stroke-dasharray='377' stroke-dashoffset='377' transform='rotate(-90 70 70)'></circle>\n"
"        <circle id='pfDot' cx='70' cy='10' r='5' fill='#ef4444'></circle></svg>\n"
"        <div class='gc'><div class='gv' id='d-pf'>-</div><div class='gu'>%</div><div class='gl'>PF</div><div class='gs' id='d-pfst'></div></div>\n"
"       </div>\n"
"       <div class='pwrcol'>\n"
"        <div class='pwrbox'><span class='wk'>Active Power (P)</span><span><span class='wv' id='d-p'>-</span><span class='wu'>kW</span></span></div>\n"
"        <div class='pwrbox'><span class='wk'>Reactive Power (Q)</span><span><span class='wv' id='d-q'>-</span><span class='wu'>kVar</span></span></div>\n"
"        <div class='pwrbox'><span class='wk'>Apparent Power (S)</span><span><span class='wv' id='d-s'>-</span><span class='wu'>kVA</span></span></div>\n"
"       </div>\n"
"      </div>\n"
"      <div class='pwrbox egy'><div class='eh'><span class='wk'>Imp.</span><span><span class='wv' id='d-eimp'>-</span><span class='wu' id='d-eimpu'>kWh</span></span></div><div class='eh'><span class='wk'>Exp.</span><span><span class='wv' id='d-eexp'>-</span><span class='wu' id='d-eexpu'>kWh</span></span></div></div>\n"
"     </div>\n"
"     <div class='dcard c3'><div class='dct'>Unbalance / Harmonics</div>\n"
"      <div class='usec'><div class='ut'>Unbalance</div><div class='ubox'>\n"
"       <div class='ubar'><span class='uk'>Voltage</span><div class='utrack'><div class='ufill' id='d-vunb-bar'></div></div><span class='uv g' id='d-vunb'>-</span></div>\n"
"       <div class='ubar'><span class='uk'>Current</span><div class='utrack'><div class='ufill' id='d-iunb-bar'></div></div><span class='uv g' id='d-iunb'>-</span></div>\n"
"      </div></div>\n"
"      <div class='hsec'><div class='ut'>Harmonics</div><div class='hgrid'>\n"
"       <div class='hcell'><div class='hv' id='d-thdu'>-</div><div class='hl'>THD-U</div></div>\n"
"       <div class='hcell'><div class='hv' id='d-thdi'>-</div><div class='hl'>THD-I</div></div>\n"
"       <div class='hcell'><div class='hv' id='d-tddi'>-</div><div class='hl'>TDD-I</div></div>\n"
"      </div></div>\n"
"     </div>\n"
"    </div>\n"
"    <div class='dgrid2'>\n"
"     <div class='dcard e1'><div class='dct'>Alarm Status <span id='as-cnt' class='dbadge'>0</span></div><div class='elist'><table class='etbl' id='as-tbl'></table></div></div>\n"
"     <div class='dcard e2'><div class='dct'>Alarm Log<button class='ebtn' id='b-clral' onclick=\"svCmd('clear_alarm')\" disabled>Clear Alarm</button></div><div class='elist'><table class='etbl' id='al-tbl'></table></div></div>\n"
"     <div class='dcard e3'><div class='dct'>Event Log<button class='ebtn' id='b-clrev' onclick=\"svCmd('clear_event')\" disabled>Clear Event</button></div><div class='elist'><table class='etbl' id='el-tbl'></table></div><div class='esum' id='el-sum'></div></div>\n"
"    </div>\n"
"   </div>\n"
/* setup page (Phase 2에서 구현) */
"   <div id='p-feeder' style='display:none'>\n"
"    <h1 class='pgh'>Feeder</h1>\n"
"    <div class='dstatus'><span id='fstat' class='on'>&#9679; live &#8635; 1s</span></div>\n"
"    <div class='fcard'><div class='fct'>Feeder Status<span class='fleg'><span><i class='on'></i>On</span><span><i class='off'></i>Off</span><span><i class='un'></i>Unregistered</span></span></div>\n"
"     <div class='fsg' id='fsg'></div><div class='fsel' id='fsel'></div></div>\n"
"    <div class='fdet'><div class='fcard fmc'><div class='fct'>Measurement</div><div id='fmeas'></div></div>\n"
"     <div class='fcol'><div class='fcard'><div class='fct'>Energy</div><div id='fegy'></div></div><div class='fcard'><div class='fct'>Phase</div><div id='fph'></div></div></div></div>\n"
"   </div>\n"
"   <div id='p-channel' style='display:none'>\n"
"    <div class='gp-head'><h1 id='chTitle'>Meter</h1><span class='gp-actions'><span id='chstat' class='ph2 on'>&#9679; live &#8635; 1s</span></span></div>\n"
"    <div class='gp-tabs' id='chTabs'>\n"
"     <a class='gp-tab on' id='ct-meter' onclick=\"chSetTab('meter')\">Meter</a>\n"
"     <a class='gp-tab' id='ct-phase' onclick=\"chSetTab('phase')\">Phase</a>\n"
"     <a class='gp-tab' id='ct-energy' onclick=\"chSetTab('energy')\">Energy</a>\n"
"     <a class='gp-tab' id='ct-minmax' onclick=\"chSetTab('minmax')\">Min/Max</a>\n"
"     <a class='gp-tab' id='ct-demand' onclick=\"chSetTab('demand')\">Demand</a>\n"
"     <a class='gp-tab' id='ct-harmonics' onclick=\"chSetTab('harmonics')\">Harmonics</a>\n"
"     <a class='gp-tab' id='ct-waveform' onclick=\"chSetTab('waveform')\">Waveform</a>\n"
"     <a class='gp-tab' id='ct-alarm' onclick=\"chSetTab('alarm')\">Alarm</a>\n"
"     <a class='gp-tab' id='ct-event' onclick=\"chSetTab('event')\">Event</a>\n"
"     <a class='gp-tab' id='ct-report' onclick=\"chSetTab('report')\">Report</a>\n"
"    </div>\n"
"    <div id='chctl' style='display:none;margin:0 0 10px;align-items:center;gap:8px'>\n"
"     <span class='ph2'>Select Option</span>\n"
"     <select id='hopt' style='width:170px' onchange=\"harmOpt=this.value;pqT=0;pollLoop()\"><option value='pv'>Phase Voltage</option><option value='lv'>Line Voltage</option><option value='cur'>Current</option></select>\n"
/* [26/11/20] SV900 Harmonics: Table | Chart 전환 */
"     <span class='hvsw'><button class='btn' id='hvt' onclick=\"harmView='table';syncHv();pqT=0;pollLoop()\">Table</button><button class='btn' id='hvc' onclick=\"harmView='chart';syncHv();pqT=0;pollLoop()\">Chart</button></span>\n"
"    </div>\n"
"    <div id='chbody'></div>\n"
"   </div>\n"
"   <div id='p-io' style='display:none'>\n"
"    <h1 class='pgh'>IO (DI / TEMP)</h1>\n"
"    <div class='dcard'><div class='dct'>IO DATA</div><div id='d-iom'></div></div>\n"
"   </div>\n"
"   <div id='p-setup' style='display:none'>\n"
"    <div class='gp-head'><h1>Configuration</h1>\n"
"     <span class='gp-actions'><button class='btn primary' id='setSave' onclick='saveSet()'>Save &amp; Apply</button><span class='ph2' id='setRes'></span></span></div>\n"
"    <div class='gp-tabs' id='setTabs'></div>\n"
"    <div class='gp-tabs gp-sub' id='setSub' style='display:none'></div>\n"
"    <div id='setBody'></div>\n"
"    <div class='setnote' id='setNote'></div>\n"
"   </div>\n"
/* Maintenance — 종전 Main Setting 의 'Command' 탭을 사이드바 독립 페이지로 뺐다.
   (GEMS3500 / confWebApp 과 같은 이름·같은 자리. 내용은 그대로 loadCommand() 가 그린다) */
"   <div id='p-maint' style='display:none'>\n"
"    <div class='gp-head'><h1>Administration</h1><span class='ph2' id='mRes'></span></div>\n"
"    <div id='mBody'></div>\n"
"    <div class='setnote' id='mNote'></div>\n"
"   </div>\n"
"  </main>\n"
"  </div>\n"
" </div>\n"
"</div>\n"
/* ---------- script ---------- */
"<script>\n"
"var $=function(i){return document.getElementById(i)};\n"
"var IS_ADMIN=false, cur='dash', NCH=3, AUTHGEN=0;\n"
"var AC=['Disabled','Temp','Freq','U1','U2','U3','U~','U12','U23','U31','Upp~','V.Unbal Uo','V.Unbal Uu','I1','I2','I3','I~','Itotal','In','P1','P2','P3','Ptotal','Q1','Q2','Q3','Qtot','D1','D2','D3','D','S1','S2','S3','Stot','PF1','PF2','PF3','PFtot','THD U1','THD U2','THD U3','THD U12','THD U23','THD U31','THD I1','THD I2','THD I3','DDmd P+','DDmd P-','DDmd Q+','DDmd Q-','DDmd S','DDmd I1','DDmd I2','DDmd I3','MDmd P+','MDmd P-','MDmd Q+','MDmd Q-','MDmd S','MDmd I1','MDmd I2','MDmd I3','UnderDev U1','UnderDev U2','UnderDev U3','OverDev U1','OverDev U2','OverDev U3','CF U1','CF U2','CF U3','CF U12','CF U23','CF U31','CF I1','CF I2','CF I3','KF I1','KF I2','KF I3','PSt1','PSt2','PSt3','Plt1','Plt2','Plt3','Sig.V1','Sig.V2','Sig.V3'];\n"
/* 7=Trans V, 8=Trans I 는 과도(Transient) 기능 미지원이라 이름 목록에서 뺐다(발생 시 '#7'/'#8'로 표시) */
"var ET={1:['Sag','sag'],2:['Swell','swell'],3:['S.Intr','intr'],4:['L.Intr','intr'],5:['OC','oc'],6:['RVC','tr'],9:['SOE','oc']};\n"
"function acn(i){return AC[i]||('#'+i)}\n"
/* 401(세션 만료/무효) 감지 시 로그인 화면 복귀 — 없으면 폴링이 계속 401을 받으며 read error로 고착됨.
   AUTHGEN: 로그인 직전에 떠난 요청의 늦은 401이 방금 성공한 로그인을 되돌리는 경합 방지 */
"function j(u,o){o=o||{};var ac=('AbortController'in window)?new AbortController():null,tm=null,g=AUTHGEN;if(ac){o.signal=ac.signal;tm=setTimeout(function(){ac.abort()},6000);}\n"
" return fetch(u,o).then(function(r){return r.text().then(function(t){if(tm)clearTimeout(tm);\n"
"  if(r.status===401&&g===AUTHGEN&&u.indexOf('/api/login')<0){IS_ADMIN=false;showLogin();}\n"
"  return{s:r.status,d:JSON.parse((t||'{}').replace(/-?\\b(inf|nan)\\b/gi,'0'))}})}).catch(function(e){if(tm)clearTimeout(tm);throw e;})}\n"
"function jp(u,o){return j(u,{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify(o)});}\n"
"function sn(a){$('setNote').textContent=IS_ADMIN?a:'Viewer: read-only.';}\n"
"function n(v,d){return(v==null||isNaN(v))?'----':Number(v).toFixed(d)}\n"
"function esc(s){return String(s).replace(/[&<>]/g,function(x){return{'&':'&amp;','<':'&lt;','>':'&gt;'}[x]})}\n"
/* theme + clock */
"function toggleTheme(){var h=document.documentElement,t=h.getAttribute('data-theme')==='light'?'dark':'light';h.setAttribute('data-theme',t);try{localStorage.setItem('theme',t)}catch(e){}tbtn()}\n"
/* [26/11/20] 테마 아이콘 = SV900 ThemeToggle 의 해(라이트)·달(다크) 16px SVG (종전 이모지) */
"var IC_SUN=\"<svg width='16' height='16' viewBox='0 0 16 16' fill='currentColor'><path d='M8 0a1 1 0 0 1 1 1v.5a1 1 0 1 1-2 0V1a1 1 0 0 1 1-1Z'/><path d='M12 8a4 4 0 1 1-8 0 4 4 0 0 1 8 0Zm-4 2a2 2 0 1 0 0-4 2 2 0 0 0 0 4Z'/><path d='M13.657 3.757a1 1 0 0 0-1.414-1.414l-.354.354a1 1 0 0 0 1.414 1.414l.354-.354ZM13.5 8a1 1 0 0 1 1-1h.5a1 1 0 1 1 0 2h-.5a1 1 0 0 1-1-1ZM13.303 11.889a1 1 0 0 0-1.414 1.414l.354.354a1 1 0 0 0 1.414-1.414l-.354-.354ZM8 13.5a1 1 0 0 1 1 1v.5a1 1 0 1 1-2 0v-.5a1 1 0 0 1 1-1ZM4.111 13.303a1 1 0 1 0-1.414-1.414l-.354.354a1 1 0 1 0 1.414 1.414l.354-.354ZM0 8a1 1 0 0 1 1-1h.5a1 1 0 0 1 0 2H1a1 1 0 0 1-1-1ZM3.757 2.343a1 1 0 1 0-1.414 1.414l.354.354A1 1 0 1 0 4.11 2.697l-.354-.354Z'/></svg>\";\n"
"var IC_MOON=\"<svg width='16' height='16' viewBox='0 0 16 16' fill='currentColor'><path d='M11.875 4.375a.625.625 0 1 0 1.25 0c.001-.69.56-1.249 1.25-1.25a.625.625 0 1 0 0-1.25 1.252 1.252 0 0 1-1.25-1.25.625.625 0 1 0-1.25 0 1.252 1.252 0 0 1-1.25 1.25.625.625 0 1 0 0 1.25c.69.001 1.249.56 1.25 1.25Z'/><path d='M7.019 1.985a1.55 1.55 0 0 0-.483-1.36 1.44 1.44 0 0 0-1.53-.277C2.056 1.553 0 4.5 0 7.9 0 12.352 3.648 16 8.1 16c3.407 0 6.246-2.058 7.51-4.963a1.446 1.446 0 0 0-.25-1.55 1.554 1.554 0 0 0-1.372-.502c-4.01.552-7.539-2.987-6.97-7ZM2 7.9C2 5.64 3.193 3.664 4.961 2.6 4.82 7.245 8.72 11.158 13.36 11.04 12.265 12.822 10.341 14 8.1 14 4.752 14 2 11.248 2 7.9Z'/></svg>\";\n"
"function tbtn(){var b=$('themeBtn');if(b)b.innerHTML=document.documentElement.getAttribute('data-theme')==='light'?IC_SUN:IC_MOON}\n"
"function p2(x){return(x<10?'0':'')+x}\n"
"function fdt(d){return d.getFullYear()+'-'+p2(d.getMonth()+1)+'-'+p2(d.getDate())+' '+p2(d.getHours())+':'+p2(d.getMinutes())+':'+p2(d.getSeconds())}\n"
/* fdtU: Date 의 UTC 게터로 표시(브라우저 tz 미적용). [26/11/20] 펌웨어 ts=UTC → ts2/devNow 가 +TZ(장치 Timezone, /api/me) 해서 장치 로컬 시각으로 */
"function fdtU(d){return d.getUTCFullYear()+'-'+p2(d.getUTCMonth()+1)+'-'+p2(d.getUTCDate())+' '+p2(d.getUTCHours())+':'+p2(d.getUTCMinutes())+':'+p2(d.getUTCSeconds())}\n"
"function clk(){var e=$('clock');if(e)e.textContent=fdt(new Date());devTick();}\n"
/* [26/11/20] 장비 시각: 읽은 값(DEVB.t)+경과 초로 매초 표시(매초 조회 안 함). devNow/tpRef 가 기준을 다시 맞춤 */
"var DEVB=null;function devSet(t){DEVB=t?{t:t,at:Date.now()}:null;devTick();}\n"
"function devTick(){if(!DEVB)return;var t=DEVB.t+Math.floor((Date.now()-DEVB.at)/1000),a=$('devNow'),b=$('devUtc'),c=$('tpT'),d=$('tpZ');\n"
" if(a)a.textContent=ts2(t);if(b)b.textContent=fdtU(new Date(t*1000));if(c)c.textContent=ts2(t);if(d)d.textContent=tzs()+'  \\u00b7  UTC '+fdtU(new Date(t*1000)).slice(11);}\n"
/* auth flow */
"function showLogin(){$('v-login').style.display='';$('v-app').style.display='none'}\n"
"function showApp(){$('v-login').style.display='none';$('v-app').style.display=''}\n"
"function me(){return j('/api/me').then(function(r){\n"
" if(r.d.auth){AUTHGEN++;IS_ADMIN=(r.d.role==='admin');if(r.d.nch)NCH=r.d.nch;TZ=+r.d.tz||0;\n"
"  $('role').textContent=r.d.user+' ('+(IS_ADMIN?'Admin':'Viewer')+')';$('role').className='role '+(IS_ADMIN?'admin':'viewer');\n"
"  ['b-clral','b-clrev'].forEach(function(id){$(id).disabled=!IS_ADMIN});\n"
"  showApp();logoLoad();go('dash');pollLoop();return true;}\n"
" showLogin();return false;});}\n"
"function logout(){j('/api/logout').then(function(){IS_ADMIN=false;showLogin()})}\n"
"$('loginForm').addEventListener('submit',function(e){e.preventDefault();\n"
" var b='username='+encodeURIComponent($('li-u').value)+'&password='+encodeURIComponent($('li-p').value);\n"
" j('/api/login',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:b}).then(function(r){\n"
"  if(r.d.ok){$('lerr').style.display='none';$('li-p').value='';me();}\n"
"  else{$('lerr').textContent='Invalid username or password';$('lerr').style.display='';}\n"
" }).catch(function(){$('lerr').textContent='Login failed';$('lerr').style.display='';});});\n"
/* nav */
"function go(pg,tab){cur=pg;ioEd=0;\n"
" ['dash','feeder','channel','io','setup','maint'].forEach(function(p){var pe=$('p-'+p);if(pe)pe.style.display=(p===pg)?'':'none';var ne=$('nav-'+p);if(ne)ne.className=(p===pg)?'on':'';var se=$('si-'+p);if(se)se.className='sitem'+(p===pg?' active':'');});\n"
/* p-channel 을 쓰는 메뉴 4개(Meter/Power Quality/Alarm·Event/Report) 활성 표시 — tab=CHG 키 */
" if(pg==='channel'&&!CHG[tab])tab=chGrp;Object.keys(CHG).forEach(function(g){var se=$('si-'+g);if(se)se.className='sitem'+(pg==='channel'&&g===tab?' active':'');});\n"
" $('crumb').textContent=(pg==='channel')?CHG[tab].t:{dash:'Dashboard',feeder:'Feeder',io:'IO',setup:'Configuration',maint:'Administration'}[pg];\n"
" if(pg==='setup')setEnter(tab);else if(pg==='channel')chEnter(tab);else if(pg==='maint')loadCommand();else pollLoop();}\n"
"(function(){var t=$('pollToggle');window.__pollOn=true;t.addEventListener('change',function(){window.__pollOn=t.checked;$('pollState').textContent=t.checked?'ON':'OFF';$('pollState').className='poll-state'+(t.checked?'':' off');});})();\n"
/* dashboard */
"function dstat(ok){var e=$('dstat');if(ok){e.className='on';e.innerHTML='&#9679; live &#8635; 1s'}else{e.className='bad';e.innerHTML='&#9679; read error'}}\n"
"function setGauge(pf){var C=377,f=Math.max(0,Math.min(1,pf/100)),col=pf>=90?'#22c55e':'#ef4444',st=pf>=90?'Normal':'Below limit';\n"
" var arc=$('pfArc');arc.setAttribute('stroke',col);arc.setAttribute('stroke-dashoffset',C*(1-f));\n"
" var a=(-90+f*360)*Math.PI/180,dt=$('pfDot');dt.setAttribute('cx',70+60*Math.cos(a));dt.setAttribute('cy',70+60*Math.sin(a));dt.setAttribute('fill',col);\n"
" $('d-pf').style.color=col;$('d-pfst').style.color=col;$('d-pfst').textContent=st;}\n"
"function setBar(id,bid,v){var e=$(id);e.textContent=n(v,1)+'%';e.className='uv '+(v>=100?'r':'g');var b=$(bid);b.style.width=Math.max(1,Math.min(100,v||0))+'%';b.className='ufill'+(v>=100?' hot':'');}\n"
"var DBLANK={u:[null,null,null],i:[null,null,null]};\n"
"function egyAuto(k){var a=Math.abs(k);if(k==null||isNaN(k))return['----','kWh'];if(a>=1e6)return[(k/1e6).toFixed(3),'GWh'];if(a>=1e3)return[(k/1e3).toFixed(3),'MWh'];return[Number(k).toFixed(2),'kWh'];}\n"
"function egySet(id,k){var r=egyAuto(k);$(id).textContent=r[0];$(id+'u').textContent=r[1];}\n"
"function renderDash(d){\n"
"  $('d-vavg').textContent=n(d.v_avg,1);$('d-iavg').textContent=n(d.i_avg,2);$('d-freq').textContent=n(d.freq,2);\n"
"  $('d-u1').textContent=n(d.u[0],1)+' V';$('d-u2').textContent=n(d.u[1],1)+' V';$('d-u3').textContent=n(d.u[2],1)+' V';\n"
"  $('d-i1').textContent=n(d.i[0],2)+' A';$('d-i2').textContent=n(d.i[1],2)+' A';$('d-i3').textContent=n(d.i[2],2)+' A';\n"
"  $('d-p').textContent=n(d.p,2);$('d-q').textContent=n(d.q,2);$('d-s').textContent=n(d.s,2);\n"
"  egySet('d-eimp',d.imp_kwh);egySet('d-eexp',d.exp_kwh);\n"
"  $('d-pf').textContent=n(d.pf,2);setGauge(d.pf==null?0:d.pf);\n"
"  setBar('d-vunb','d-vunb-bar',d.u_unbal);setBar('d-iunb','d-iunb-bar',d.i_unbal);\n"
"  $('d-thdu').textContent=n(d.thd_u,1)+'%';$('d-thdi').textContent=n(d.thd_i,1)+'%';$('d-tddi').textContent=n(d.tdd_i,1)+'%';}\n"
"var dashCh=1,dAlm=[0,0,0,0];\n"
"function dChBtns(){for(var c=1;c<=3;c++){var b=$('dch'+c);if(!b)continue;b.style.display=(c<=NCH)?'':'none';b.className='dchb'+(dAlm[c]?' al':' ok')+(c===dashCh?' on':'');b.title=dAlm[c]?(dAlm[c]+' active alarm(s)'):'No active alarm';}$('dtitle').textContent='Dashboard - CH'+dashCh;}\n"
"function dSel(c){if(c===dashCh)return;dashCh=c;dChBtns();renderDash(DBLANK);loadDash();}\n"
"function loadDash(){var want=dashCh;dChBtns();return j('/api/dashboard?ch='+want).then(function(r){if(want!==dashCh)return;if(!r.d.ok){renderDash(DBLANK);dstat(false);return}\n"
"  renderDash(r.d.data);$('dmeas').textContent='Measured: '+fdt(new Date());dstat(true);\n"
" }).catch(function(){if(want!==dashCh)return;renderDash(DBLANK);dstat(false)});}\n"
"function loadIom(){return j('/api/dashboard').then(function(r){if(!r.d.ok)return;var d=r.d.data;if(d&&d.iom){iomDat=d.iom;if(!ioEd)renderIom();}}).catch(function(){});}\n"
"var ioEd=0,iomDat=null;\n"
"function renderIom(){var io=iomDat;if(!io)return;var k,ed=ioEd&&IS_ADMIN,di=\"<div class='hsub'>DI</div><table class='ctbl hsm'><tr><th>P</th><th>Type</th><th>Deb</th><th>Scale</th><th>St</th><th>Pulse</th></tr>\";\n"
" for(k=0;k<4;k++){var ty,de,sc;if(ed){ty=\"<select data-addr='\"+(7762+k)+\"' data-type='u16' data-orig='\"+io.dt[k]+\"'><option value='0'\"+(io.dt[k]==0?' selected':'')+\">DI</option><option value='1'\"+(io.dt[k]==1?' selected':'')+\">PI</option></select>\";de=\"<input type='number' min='4' max='64' data-addr='\"+(7766+k)+\"' data-type='u16' data-orig='\"+io.db[k]+\"' value='\"+io.db[k]+\"' style='width:50px'>\";sc=\"<input type='number' data-addr='\"+(7770+k)+\"' data-type='u16' data-orig='\"+io.sc[k]+\"' value='\"+io.sc[k]+\"' style='width:50px'>\";}else{ty=(io.dt[k]==1?'PI':'DI');de=io.db[k];sc=io.sc[k];}di+=\"<tr><td class='rk'>#\"+k+\"</td><td>\"+ty+\"</td><td>\"+de+\"</td><td>\"+sc+\"</td><td>\"+io.di[k]+\"</td><td>\"+io.pi[k]+\"</td></tr>\";}di+='</table>';\n"
" var hasPI=(io.dt[0]==1||io.dt[1]==1||io.dt[2]==1||io.dt[3]==1);\n"
" if(IS_ADMIN)di+=ed?\"<div class='pgctl'><button class='btn primary' onclick='ioSave()'>Save</button><button class='btn' onclick='ioEd=0;renderIom()'>Cancel</button></div>\":\"<div class='pgctl'><button class='btn' onclick='ioEd=1;renderIom()'>Edit</button><button class='btn warn' onclick='clearPI()'\"+(hasPI?'':' disabled')+\">Clear PI</button></div>\";\n"
" var tp='';if(NCH!==3){tp=\"<div class='hsub'>Temperature</div><table class='ctbl hsm'><tr><th>P</th><th>Temp(&#8451;)</th></tr>\";for(k=0;k<4;k++)tp+=\"<tr><td class='rk'>#\"+k+\"</td><td>\"+n(io.temp[k],1)+\"</td></tr>\";tp+='</table>';}\n"
" $('d-iom').innerHTML=\"<div style='display:flex;gap:14px;flex-wrap:wrap'><div style='flex:1;min-width:300px'>\"+di+\"</div>\"+(tp?\"<div style='min-width:150px'>\"+tp+\"</div>\":'')+\"</div>\";}\n"
"function ioSave(){var els=document.querySelectorAll('#d-iom [data-addr]'),c=[],i=0;els.forEach(function(e){if(e.value!==e.getAttribute('data-orig'))c.push(e);});if(!c.length){ioEd=0;renderIom();return;}(function w(){if(i>=c.length){ioEd=0;j('/api/savecfg',{method:'POST'}).then(function(){setTimeout(pollLoop,300);});return;}var e=c[i++],v=+e.value,mn=e.getAttribute('min'),mx=e.getAttribute('max');if(mn)v=Math.max(+mn,v);if(mx)v=Math.min(+mx,v);jp('/api/setreg',{addr:+e.getAttribute('data-addr'),type:'u16',val:v}).then(w).catch(w);})();}\n"
"function chip(c){return \"<span class='chchip'>CH\"+c+'</span>'}\n"
"var TZ=0;function ts2(s){return s?fdtU(new Date((s+TZ*60)*1000)):'-'}\n"
"function loadEvents(){return j('/api/sv300/events').then(function(r){if(!r.d.ok)return;var d=r.d;\n"
"  dAlm=[0,0,0,0];d.status.forEach(function(x){if(x.chn>=1&&x.chn<=3)dAlm[x.chn]++;});dChBtns();\n"
"  $('as-cnt').textContent=d.status.length;$('as-cnt').className='dbadge'+(d.status.length?' hot':'');\n"
"  var h=\"<tr><th>Alarm Channel</th><th>State</th><th>Count</th></tr>\";\n"
"  if(!d.status.length)h+=\"<tr><td class='empty' colspan='3'>\\u2713 No active alarms</td></tr>\";\n"
"  d.status.forEach(function(x){h+='<tr><td>'+chip(x.chn)+' '+esc(acn(x.chan))+\"</td><td><span class='st set'>Set</span></td><td>\"+x.count+'</td></tr>'});$('as-tbl').innerHTML=h;\n"
"  h=\"<tr><th>Alarm Channel</th><th>State</th><th>Value</th><th>Time</th></tr>\";\n"
"  if(!d.alarmlog.length)h+=\"<tr><td class='empty' colspan='4'>No alarm log</td></tr>\";\n"
"  d.alarmlog.forEach(function(x){h+='<tr><td>'+chip(x.chn)+' '+esc(acn(x.chan))+\"</td><td><span class='st \"+(x.set?'set':'clr')+\"'>\"+(x.set?'Set':'Clear')+'</span></td><td>'+n(x.value,2)+\"</td><td class='mono'>\"+ts2(x.ts)+'</td></tr>'});$('al-tbl').innerHTML=h;\n"
"  h=\"<tr><th>Type</th><th>Start</th><th>Dur(ms)</th><th>Phase</th><th>Level</th></tr>\";\n"
"  if(!d.eventlog.length)h+=\"<tr><td class='empty' colspan='5'>No events</td></tr>\";\n"
"  d.eventlog.forEach(function(x){var t=ET[x.type]||['#'+x.type,'oc'],ph=[];if(x.mask&1)ph.push('L1');if(x.mask&2)ph.push('L2');if(x.mask&4)ph.push('L3');\n"
"   h+=\"<tr><td><span class='evt \"+t[1]+\"'>\"+t[0]+'</span> '+chip(x.chn)+\"</td><td class='mono'>\"+ts2(x.ts)+'</td><td>'+x.dur+'</td><td>'+(ph.join(',')||'-')+'</td><td>'+n(x.level,2)+'</td></tr>'});$('el-tbl').innerHTML=h;\n"
"  var s=d.summary,L=[['Sag',s.sag],['Swell',s.swell],['Short Intr',s.sintr],['Long Intr',s.lintr],['Over Current',s.oc]],e='';\n"
"  L.forEach(function(x){e+=\"<div class='sb'><span>\"+x[0]+'</span><b>'+x[1]+'</b></div>'});$('el-sum').innerHTML=e;\n"
" }).catch(function(){});}\n"
"function svCmd(cmd){var lbl={clear_alarm:'Clear Alarm',clear_event:'Clear Event'}[cmd];\n"
" if(!confirm(lbl+' - proceed?'))return;\n"
" jp('/api/sv300/command',{cmd:cmd}).then(function(r){\n"
"  if(r.s===403){alert('Admin only');return}if(!r.d.ok){alert('Command failed');return}loadEvents();});}\n"
/* setup */
"var OPTDIS={};\n"
"var OPT={snmp_ver:{0:'v1/v2c',1:'v1/v2c/v3',2:'v3 only'},snmp_v3proto:{0:'SHA-1',1:'SHA-256'},freq:{0:'60 Hz',1:'50 Hz'},va_type:{0:'RMS (S=VA)',1:'Vector'},pf_sign:{0:'IEC',1:'IEEE'},demand_interval:{0:'1 min',1:'5 min',2:'15 min',3:'30 min',4:'60 min'},minmax_reset:{0:'None',1:'Daily',2:'Weekly (PQ Report Start Day)',3:'Monthly'},timezone:{'-720':'UTC-12:00','-600':'Hawaii -10:00','-540':'Alaska -09:00','-480':'Pacific -08:00','-420':'Mountain -07:00','-360':'Central -06:00','-300':'Eastern -05:00','-180':'-03:00','0':'UTC +00:00','60':'Berlin +01:00','120':'Athens +02:00','180':'Moscow +03:00','210':'Tehran +03:30','240':'Dubai +04:00','300':'Karachi +05:00','330':'India +05:30','345':'Nepal +05:45','360':'Dhaka +06:00','420':'Bangkok +07:00','480':'Shanghai +08:00','540':'Seoul +09:00','570':'Adelaide +09:30','600':'Sydney +10:00','720':'Auckland +12:00'}};\n"
/* [26/11/20] card 2 'ETC' → 'Metering'(주파수·VA/PF 방식·Demand·Max/Min·Test Mode 는 모두 계측·계산 설정).
   GCARD: General 카드 머리(SV900 형식) [강조색, 아이콘 symbol]. GSECT: 카드 안 소제목, GPAIR: 이 키와 다음 항목을 2열로 */
/* card 7(Test Mode)은 Configuration 배치 목록에 없음 — Administration 에서만 표시 */
"var CARDN=['Device Information','Communication','Metering','Status','SNMP','MQTT','Remote Link','Test Mode'],setCur='general';\n"
"var GCARD=[['#22c55e','i-rpt'],['#67BFFF','i-wifi'],['#F97316','i-dash'],null,['#8470FF','i-server'],['#3b82f6','i-meter'],['#ec4899','i-link'],null];\n"
"var GSECT={cur_ip:'TCP/IP',mb_tcp:'Modbus',sntp:'SNTP'},GPAIR={ip:1,gateway:1,tcp_port:1,mqtt_host:1,mqtt_user:1,mqtt_interval:1,snmp_ver:1};\n"
"var WM={0:'not used',1:'3P4W',2:'3P3W(2CT)',3:'3P3W(3CT)',4:'1P2W(L1)',5:'1P2W(L2)',6:'1P2W(L3)',7:'1P3W',8:'SIM'};\n"
"var CT2M={0:'5A',1:'100mA/333mV',2:'Rogowski'},ZCTM={1:'200mV:100mV',2:'200mV:1.5mA',3:'200mV:0.1mA'},DIM={0:'DI',1:'PI'},DIRM={0:'+',1:'-'};\n"
"var PT_F=[{o:0,l:'Wiring Mode',t:'u16',opt:WM},{o:2,l:'V Nominal',t:'u32'},{o:4,l:'PT1',t:'u32'},{o:6,l:'PT2',t:'u16'}];\n"
/* hid:1 = 교정/제조사 값이라 화면에서 감춤(값은 그대로 유지·저장 안 건드림). 다시 노출하려면 hid:1만 지우면 된다 */
"var CT_F=[{o:0,l:'I Nominal (%)',t:'u16'},{o:1,l:'CT1',t:'u16'},{o:2,l:'CT2',t:'u16',opt:CT2M},{o:3,l:'Turns',t:'u16',hid:1},{o:4,l:'Start I',t:'u16',sc:1000},{o:5,l:'CT1 Dir',t:'u16',opt:DIRM},{o:6,l:'CT2 Dir',t:'u16',opt:DIRM},{o:7,l:'CT3 Dir',t:'u16',opt:DIRM},{o:8,l:'Rogowski',t:'u16',hid:1},{o:9,l:'Phase Ofs 1',t:'i16',hid:1},{o:10,l:'Phase Ofs 2',t:'i16',hid:1},{o:11,l:'Phase Ofs 3',t:'i16',hid:1},{o:12,l:'ZCT Type',t:'u16',opt:ZCTM},{o:13,l:'ZCT Scale',t:'u16',hid:1}];\n"
/* [26/11/19] btn: 행(Run) 대신 System 카드 위 SV900 형식 버튼(fr=Factory Reset 보라·집+톱니, rb=Reboot 분홍·전원). 순서도 SV900(초기화 → 재부팅) */
/* Save Set(7799)은 뺐다 — Configuration 'Save & Apply'(/api/savecfg)와 Energy 편집이 이미 7799 로 저장(중복) */
"var CMDS=[{g:'System',l:'Factory Reset',addr:7814,danger:2,btn:'fr'},{g:'System',l:'Reboot',addr:7798,danger:1,note:'reboot',btn:'rb'},{g:'System',l:'Set Time',addr:7788,utc:1}];\n"
/* [26/11/19] System Status — 종전 General 'Status' 카드(METER_INFO 7092~7101). Administration 에서 1초마다 갱신 */
"var SYSST=['Heart Bit','Modbus RX','Alarm STS','Event STS','RSTP STS #0','RSTP STS #1','SNTP STS','DEV STS','NET STS','TOT STS'];\n"
"function sysStat(){if(!$('ss0'))return Promise.resolve();return Promise.all([j('/api/regs?addr=7092&n=10').then(function(r){if(!r.d||!r.d.ok)return;SYSST.forEach(function(l,k){var e=$('ss'+k);if(e)e.textContent=r.d.words[k];});}),fsStat().catch(function(){})]);}\n"
/* [26/12/02] NOR 남은 공간·조각 모음 결과(/api/fsinfo, FS_task 1시간 점검값) — 콘솔 없이 원격 장비 상태 확인용 */
"var FSST=['NOR Free','NOR Checked','Last Defrag','Defrag Result','Last Reset','Up Since'];\n"
/* [26/12/14] 리셋 원인(같은 /api/fsinfo 응답, 추가 요청 없음). @시각 = 계획 없는 리셋 직전 마지막 생존 시각 */
"var RSTN=['-','Power-on','Ext reset','Brown-out','Int WDT','Reboot cmd','FW update','Factory reset','Task stall'];\n"
"function kbs(k){return k>=1024?(k/1024).toFixed(1)+' MB':k+' KB'}\n"
/* 꺼져 있던 시간 = 부팅 시각 - 마지막 생존 시각(부트로더 수 초 포함). 수 초 = WDT/리셋, 길면 정전 */
"function dur(s){return s<120?s+'s':s<7200?Math.round(s/60)+'m':s<172800?(s/3600).toFixed(1)+'h':Math.round(s/86400)+'d'}\n"
"function fsStat(){return j('/api/fsinfo').then(function(r){var d=r.d;if(!d||!d.ok)return;\n"
" var v=[d.valid?kbs(d.free):'-',d.valid?ts2(d.chk):'-',d.dfTs?ts2(d.dfTs):'-',\n"
"  d.dfTs?((d.dfRc?'FAIL '+d.dfRc:'OK')+' '+(d.dfMs/1000).toFixed(1)+'s, '+kbs(d.dfFrom)+' \\u2192 '+kbs(d.dfTo)):(d.dfPost?'postponed x'+d.dfPost:'-'),\n"
"  (RSTN[d.rc]||('? '+d.rc))+(d.rc==8?' #'+d.rt:'')+((d.rc<5||d.rc==8)&&d.ra?' @'+ts2(d.ra)+(d.boot>d.ra?' (off '+dur(d.boot-d.ra)+')':''):''),\n"
"  d.boot?ts2(d.boot)+' (#'+d.bc+')':'-'];\n"
" FSST.forEach(function(l,k){var e=$('fs'+k);if(e){e.textContent=v[k];e.title=v[k];}});});}\n"
"var SYSICO={fr:\"<svg viewBox='0 0 24 24' stroke-width='1.25'><path d='M19 14v-2h2l-9 -9l-9 9h2v7a2 2 0 0 0 2 2h2.5'/><path d='M9 21v-6a2 2 0 0 1 2 -2h2a2 2 0 0 1 1.75 1.032'/><path d='M15.536 17.586a2.123 2.123 0 0 0 -2.929 0a1.951 1.951 0 0 0 0 2.828c.809 .781 2.12 .781 2.929 0c.809 -.781 -.805 .778 0 0l1.46 -1.41l1.46 -1.419'/><path d='M15.54 17.582l1.46 1.42l1.46 1.41c.809 .78 -.805 -.779 0 0s2.12 .781 2.929 0a1.951 1.951 0 0 0 0 -2.828a2.123 2.123 0 0 0 -2.929 0'/></svg>\",\n"
" rb:\"<svg viewBox='0 0 24 24' stroke-width='2'><line x1='12' y1='6' x2='12' y2='12'/><path d='M17 7.5a6.5 6.5 0 1 1-10 0'/></svg>\"};\n"
/* 'Command' 탭은 사이드바 Maintenance 페이지로 옮겼다 (loadCommand) */
/* Transient 탭은 기능 미지원이라 화면에서 감춤(CSECT.transient 정의는 유지) — 다시 노출하려면 ['transient','Transient']를 PQ Event 뒤에 되살린다 */
/* [26/11/19] Alarm Def 탭(항목 1개: compare Time Delay 6854)은 Alarm Settings 탭 맨 위 행으로 합침(loadAlarm, 종전 CSECT.almdef 삭제) */
"var CHAN_TABS=[['pqevent','PQ Event'],['waveform','Waveform'],['trend','Trend'],['pqreport','PQ Report'],['alarm','Alarm Settings']];\n"
/* [26/11/19] Configuration = SV900 구성. 위 탭 General | Meter | Feeder, 아래 줄(작은 탭)은 그룹의 세부 탭.
   General = 종전 Main Setting General / Meter = 종전 Channel Setting(CHAN_TABS) / Feeder = 종전 Main Setting PT·CT.
   setCur(세부 탭 키)·reloadSet·loadCSect 는 그대로. confLast: 그룹별 마지막 세부 탭 */
"var CONF_TABS=[['general','General'],['meter','Meter'],['feeder','Feeder']],CONF_SUB={meter:CHAN_TABS,feeder:[['pt','PT'],['ct','CT']]},confGrp='general',confLast={};\n"
"function setEnter(g){if(g==='chan')g='meter';if(g!=='general'&&!CONF_SUB[g])g='general';confGrp=g;var h='';\n"
" CONF_TABS.forEach(function(p){h+=\"<a class='gp-tab\"+(p[0]===g?' on':'')+\"' data-g='\"+p[0]+\"'>\"+p[1]+'</a>';});var st=$('setTabs');st.innerHTML=h;\n"
" st.onclick=function(e){var a=e.target.closest('a[data-g]');if(a)setEnter(a.getAttribute('data-g'));};var S=CONF_SUB[g];setTab(S?(confLast[g]||S[0][0]):'general');}\n"
"function setTab(t){setCur=t;var S=CONF_SUB[confGrp],h='';if(S){confLast[confGrp]=t;S.forEach(function(p){h+=\"<a class='gp-tab\"+(p[0]===t?' on':'')+\"' data-t='\"+p[0]+\"'>\"+esc(p[1])+'</a>';});}\n"
" var st=$('setSub');st.innerHTML=h;st.style.display=S?'':'none';st.onclick=function(e){var a=e.target.closest('a[data-t]');if(a)setTab(a.getAttribute('data-t'));};\n"
" $('setSave').style.display=IS_ADMIN?'':'none';$('setRes').textContent='';$('setBody').innerHTML=\"<p class='stub'>loading...</p>\";reloadSet();}\n"
"function reloadSet(){var t=setCur;if(t==='general')loadGeneral();else if(t==='pt')loadGroup('pt');else if(t==='ct')loadGroup('ct');else if(t==='alarm')loadAlarm();else loadCSect(t);}\n"
"var CSECT={pqevent:[[6700,'Level','Over Current'],[6701,'Cycle','Over Current'],[6702,'Trigger Action','Over Current'],[6703,'holdOff Cycle','Over Current'],[6706,'Level(%)','Sag',1],[6707,'Cycle','Sag',1],[6708,'Trigger Action','Sag',1],[6709,'holdOff Cycle','Sag',1],[6712,'Level(%)','Swell',1],[6713,'Cycle','Swell',1],[6714,'Trigger Action','Swell',1],[6715,'holdOff Cycle','Swell',1],[6718,'Level(%)','Interruption',1],[6719,'Time(s)','Interruption',1],[6720,'Trigger Action','Interruption',1],[6721,'holdOff Cycle','Interruption',1]],transient:[[6724,'HoldOff(ms)','Voltage',1],[6725,'Abs Peak(%)','Voltage',1],[6726,'Fast Change','Voltage',1],[6727,'Trigger Action','Voltage',1],[6728,'HoldOff','Current'],[6729,'Abs Peak','Current'],[6730,'Fast Change','Current'],[6731,'Trigger Action','Current']],waveform:[[6746,'Pre trigger (cycle)'],[6747,'Post trigger (cycle)']],pqreport:[[6844,'Active','',1],[6845,'Start Day','',1]]};\n"
/* Trend: Version 행(g[2])은 내부값이라 화면에서 감춤 — 다시 노출하려면 주석 처리된 push를 되살린다 */
"(function(){var t=[];[[1,6764,6766,6767],[2,6783,6785,6786],[3,6802,0,6805],[4,6821,0,6824]].forEach(function(g){var gn='Group '+g[0];t.push([g[1],'Active',gn]);t.push([g[1]+1,'Interval',gn]);/*if(g[2])t.push([g[2],'Version',gn]);*/for(var k=0;k<16;k++)t.push([g[3]+k,'Ch'+(k+1),gn]);});CSECT.trend=t;})();\n"
/* CSECT 탭 중 Active 행을 토글 버튼으로 낼 것들. hide=1 이면 OFF 시 같은 그룹의 나머지 행을 숨긴다. */
"var CSTOG={trend:{k:'Active',hide:1},pqreport:{k:'Active',hide:0}};\n"
/* 파형 캡처 최대 길이(cycle) — 펌웨어 wavePreCaptureLF()가 pre+post를 30으로 클램프(N_LFCAP=30cyc@50Hz) */
"var WF_MAX=30;\n"
"function wfPre(el){if(el.value===''){setMark(el);return;}var v=Math.round(+el.value);if(isNaN(v)||v<0)v=0;if(v>WF_MAX)v=WF_MAX;if(+el.value!==v)el.value=v;\n"
" var po=el.closest('.setcard').querySelector(\"[data-wf='post']\");if(po){po.value=WF_MAX-v;setMark(po);}setMark(el);}\n"
"function loadCSect(key){var f=CSECT[key];if(!f){$('setBody').innerHTML=\"<p class='stub'>-</p>\";return;}var lo=f[0][0],hi=f[0][0];f.forEach(function(p){if(p[0]<lo)lo=p[0];if(p[0]>hi)hi=p[0];});var nn=hi-lo+1;\n"
/* 모든 항목이 CH1 전용(p[3])인 탭(PQ Report — EN50160은 M0만 산출)은 CH1 카드만 */
" var nc=f.every(function(p){return p[3];})?1:NCH,_chs=[];for(var _k=1;_k<=nc;_k++)_chs.push(_k);\n"
" Promise.all(_chs.map(function(ch){return j('/api/regs?addr='+(lo+(ch-1)*10000)+'&n='+nn).then(function(r){return (r.d&&r.d.ok)?r.d.words:null;}).catch(function(){return null;});})).then(function(bl){if(setCur!==key)return;\n"
"  var h=\"<div class='setgrid'>\";for(var ch=1;ch<=nc;ch++){var wds=bl[ch-1];h+=\"<div class='setcard'><h3>CH\"+ch+'</h3>';\n"
"   if(!wds){h+=\"<p class='stub'>no data</p>\";}else{var pg=null,gi=0,tg=CSTOG[key],dis=IS_ADMIN?'':'disabled';\n"
"    f.forEach(function(p){if(ch>1&&p[3])return;var g=p[2]||'';if(g&&g!==pg){gi++;h+=\"<div class='sgrp'>\"+esc(g)+\"</div>\";}pg=g;\n"
"     var addr=p[0]+(ch-1)*10000,v=wds[p[0]-lo]||0,gk=(tg&&tg.hide)?('g'+ch+'_'+gi):'',d=\"data-addr='\"+addr+\"' data-type='u16' data-orig='\"+v+\"'\",ctl;\n"
"     if(tg&&p[1]===tg.k){ctl=togBtn(d,v==1,dis,gk,0,tg.hide);}\n"
/* Trend Ch1~16 = 기록 항목 번호(almTbl 인덱스, Alarm Settings Channel과 같은 AC 목록) → 드롭다운 */
"     else if(key==='trend'&&/^Ch\\d+$/.test(p[1])){ctl=\"<select \"+d+(gk?(\" data-k='\"+gk+\"'\"):'')+' '+dis+\" onchange='setMark(this)'>\";for(var ai=0;ai<AC.length;ai++)ctl+=\"<option value='\"+ai+\"'\"+(ai==v?' selected':'')+'>'+esc(AC[ai])+'</option>';if(v>=AC.length)ctl+=\"<option value='\"+v+\"' selected>#\"+v+'</option>';ctl+='</select>';}\n"
/* PQ Report Start Day: 0=Sun ~ 6=Sat */
"     else if(p[1]==='Start Day'){ctl=\"<select \"+d+' '+dis+\" onchange='setMark(this)'>\";['Sun','Mon','Tue','Wed','Thu','Fri','Sat'].forEach(function(dn,di){ctl+=\"<option value='\"+di+\"'\"+(di==v?' selected':'')+'>'+dn+'</option>';});if(v>6)ctl+=\"<option value='\"+v+\"' selected>#\"+v+'</option>';ctl+='</select>';}\n"
"     else if(p[1]==='Trigger Action'){ctl=\"<select \"+d+' '+dis+\" onchange='setMark(this)'><option value='0'\"+(v==0?' selected':'')+\">NONE</option><option value='1'\"+(v==1?' selected':'')+\">EVENT</option><option value='2'\"+(v==2?' selected':'')+\">WAVE CAPTURE</option></select>\";}\n"
/* Waveform: Pre만 입력, Post = WF_MAX - Pre 자동(읽기전용) */
"     else if(key==='waveform'){var wpre=(p[0]===6746);ctl=\"<input type='number' min='0' max='\"+WF_MAX+\"' \"+d+\" data-wf='\"+(wpre?'pre':'post')+\"' value='\"+v+\"' \"+(wpre?(dis+\" oninput='wfPre(this)'\"):\"readonly tabindex='-1'\")+'>';}\n"
"     else{ctl=\"<input type='number' \"+d+(gk?(\" data-k='\"+gk+\"'\"):'')+\" value='\"+v+\"' \"+dis+\" oninput='setMark(this)'>\";}\n"
"     h+=\"<div class='srow'><span class='sk'>\"+esc(p[1])+\"</span>\"+ctl+\"</div>\";});\n"
"    if(key==='waveform')h+=\"<div class='setnote'>Max \"+WF_MAX+\" cycles (Pre + Post). Post is set automatically.</div>\";\n"
"    if(key==='pqreport')h+=\"<div class='setnote'>EN50160 report is calculated on CH1 and applies to all channels.</div>\";}\n"
"   h+='</div>';}h+='</div>';$('setBody').innerHTML=h;togDeps($('setBody'));sn('Save & Apply.');});}\n"
"function fmtV(f){return (f.type==='bool')?(f.val?'On':'Off'):esc(f.val)}\n"
/* 0/1 항목은 체크박스 대신 토글 버튼(gems3500_keil5 참조). 값은 value 속성에 실리므로
   setMark/saveSet 는 기존 경로 그대로 동작한다(<button>.value = '0'|'1'). */
"function togBtn(d,on,dis,dep,inv,hid){return \"<button type='button' class='tog\"+(on?' on':'')+\"' \"+d+\" value='\"+(on?1:0)+\"' \"+dis+(dep?(\" data-dep='\"+dep+\"'\"):'')+(inv?\" data-inv='1'\":'')+(hid?\" data-hide='1'\":'')+\" onclick='togClick(this)'><span class='knob'></span><span class='txt'>\"+(on?'ENABLE':'DISABLE')+\"</span></button>\";}\n"
"function togClick(b){if(b.disabled)return;var on=(b.value!=='1');b.value=on?'1':'0';b.classList.toggle('on',on);var t=b.querySelector('.txt');if(t)t.textContent=on?'ENABLE':'DISABLE';setMark(b);togDeps(b.closest('#setBody,#tmBody')||$('setBody'));}\n"
/* data-dep = 종속 필드 key 목록(콤마 구분).
   data-inv=1 : 켜졌을 때 잠근다 — DHCP 처럼 자동할당이라 수동입력이 무의미한 경우.
   data-hide=1: 비활성 대신 행 자체를 숨긴다(Trend 그룹).
   잠기거나 숨겨진 필드도 값은 DOM 에 남아 saveSet 수집에서 빠지지 않는다. */
"function togDeps(root){if(!root)return;root.querySelectorAll('button.tog[data-dep]').forEach(function(b){\n"
" var on=(b.value==='1'),inv=b.getAttribute('data-inv')==='1',hid=b.getAttribute('data-hide')==='1',lock=b.disabled||(inv?on:!on);\n"
" b.getAttribute('data-dep').split(',').forEach(function(k){root.querySelectorAll(\"[data-k='\"+k.trim()+\"']\").forEach(function(el){\n"
"  if(hid){var r=el.closest('.srow');if(r)r.style.display=lock?'none':'';}else el.disabled=lock;});});});if(window.snmpVerDeps)snmpVerDeps();}\n"
"var GDEP={dhcp:['ip,subnet,gateway,dns',1],mb_tcp:['tcp_port,device_id',0],sntp:['sntp_server,sntp_interval',0],mqtt:['mqtt_host,mqtt_port,mqtt_interval,mqtt_qos,mqtt_retain,mqtt_keepalive,mqtt_client,mqtt_user,mqtt_pass,mqtt_topic',0],snmp:['snmp_ver,snmp_v3proto,snmp_trap,trap_ip,snmp_community,snmp_contact,snmp_location',0],snmp_trap:['trap_ip',0],test_mode:['update_interval',0]};\n"
"function ctlOf(f){var d=\"data-addr='\"+f.addr+\"' data-type='\"+f.type+\"' data-orig='\"+esc(f.val)+\"' data-k='\"+f.k+\"'\",dis=IS_ADMIN?'':'disabled';\n"
" if(f.ro)return \"<span class='sv' data-k='\"+f.k+\"'>\"+fmtV(f)+\"</span><span class='rtag'>R</span>\";\n"
" if(OPT[f.k]){var o=OPT[f.k],s=\"<select \"+d+' '+dis+\" onchange='setMark(this)'>\";for(var k in o)s+=\"<option value='\"+k+\"'\"+((''+k)===(''+f.val)?' selected':'')+((OPTDIS[f.k]&&OPTDIS[f.k][k])?' disabled':'')+'>'+esc(o[k])+'</option>';return s+'</select>';}\n"
" if(f.type==='bool'){var g=GDEP[f.k];return togBtn(d,!!f.val,dis,g?g[0]:'',g?g[1]:0,0);}\n"
" var tp=(f.type==='ip'||f.type==='str')?'text':'number',ml=(f.type==='str'&&f.nw)?(\" data-nw='\"+f.nw+\"' maxlength='\"+(f.nw*2-1)+\"'\"):'';\n"
" return \"<input type='\"+tp+\"' \"+d+ml+\" value='\"+esc(f.val)+\"' \"+dis+\" oninput='setMark(this)'>\";}\n"
/* [26/11/19] 종전 Status 카드(실시간 값·1초 갱신 STF/loadStatus)는 Administration 'System Status'(SYSST)로 이동.
   항목이 없는 카드(지금은 3)는 그리지 않는다 */
"function loadGeneral(){return j('/api/general').then(function(r){if(!r.d.ok){$('setBody').innerHTML=\"<p class='stub'>load error</p>\";return;}\n"
" var cs=CARDN.map(function(){return [];});r.d.fields.forEach(function(f){cs[f.card].push(f)});var h=\"<div class='setgrid'>\";\n"
/* [26/11/20] 배치: 윗줄 Metering·Communication·MQTT·SNMP, 아랫줄 Device Information·Remote Link(각 2칸 폭, 같은 높이) */
" [2,1,5,4,0,6].forEach(function(ci){var fs=cs[ci];if(!fs||!fs.length)return;var g=GCARD[ci]||['#3b82f6','i-setup'],pr=0;\n"
"  h+=\"<div class='setcard gc\"+(ci===0||ci===6?' gwide':'')+\"' style='--gc:\"+g[0]+\"'\"+(ci===4?\" id='snmpCard'\":ci===6?\" id='rlCard'\":'')+\"><h3><span class='gci'><svg><use href='#\"+g[1]+\"'/></svg></span>\"+CARDN[ci]+'</h3>'+(ci===6?\"<div class='rlbody'><div class='rlL'>\":ci===0?\"<div class='gcols'><div>\":'');\n"
"  fs.forEach(function(f){var r=\"<div class='srow'><span class='sk'>\"+esc(f.label)+'</span>'+ctlOf(f)+'</div>';if(GSECT[f.k])h+=\"<div class='sgrp'>\"+GSECT[f.k]+'</div>';\n"
/* Device Information: 왼쪽 열 Serial·MAC | 오른쪽 열 HW·FW Version·FW Build (mac 뒤에서 열 바꿈) */
"   if(GPAIR[f.k]){h+=\"<div class='spair'>\"+r;pr=1;}else if(pr){h+=r+'</div>';pr=0;}else h+=r;if(ci===0&&f.k==='mac')h+='</div><div>';});\n"
"  if(pr)h+='</div>';h+=(ci===6?\"</div><div class='rlR'></div></div>\":ci===0?'</div></div>':'')+'</div>';});\n"
" h+='</div>';$('setBody').innerHTML=h;togDeps($('setBody'));sn('Save & Apply.');return loadSnmpStr().then(loadRemoteLog);});}\n"
/* Remote Link 카드 — 서명링크 설명 + 최근 원격 로그인 기록(admin만, /api/remotelog) */
/* [26/11/20] Remote Link 2열: 왼쪽(.rlL)=On/Off·설명, 오른쪽(.rlR)=로그인 기록 */
"function loadRemoteLog(){var c=document.querySelector('#rlCard .rlL')||$('rlCard'),cr=document.querySelector('#rlCard .rlR')||c;if(!c)return;c.insertAdjacentHTML('beforeend',\"<div class='setnote'>Allows one-time signed links from the remote dashboard server. <b>Off by default.</b> Applies on Save.</div>\");\n"
" if(!IS_ADMIN)return;return j('/api/remotelog').then(function(r){if(!r.d||!r.d.ok)return;var h=\"<table class='settbl'><tr><th>Time</th><th>Account</th><th>From</th><th>Result</th></tr>\";\n"
"  if(!r.d.log.length)h+=\"<tr><td colspan='4'>No remote login</td></tr>\";\n"
/* [26/11/20] 화면은 최근 3건만(Device Information 높이 안에 들어가게). 장비는 REMOTE_LOG_KEEP(20)건 그대로 보관 */
"  r.d.log.slice(0,3).forEach(function(e){h+='<tr><td>'+ts2(e.ts)+'</td><td>'+esc(e.acct)+'</td><td>'+esc(e.ip)+'</td><td>'+(e.ok?'OK':'Bad signature')+'</td></tr>';});\n"
"  cr.insertAdjacentHTML('beforeend',h+'</table>');var hd=document.querySelector('#rlCard h3');\n"
/* 요약은 제목 줄 오른쪽(카드 높이를 늘리지 않게). 거부 = 부팅 후 형식·계정·nonce·횟수 제한으로 버린 요청 */
"  if(hd)hd.insertAdjacentHTML('beforeend',\"<span class='rlsum' title='Rejected since boot (format/account/nonce/rate)'>latest \"+Math.min(3,r.d.log.length)+'/'+r.d.log.length+' &middot; rejected '+r.d.rejected+'</span>');}).catch(function(){});}\n"
/* SNMP 문자열(snmp.d) — data-addr 대신 data-snmp. 커뮤니티는 비밀값이라 값을 받지 않고 새로 입력할 때만 저장 */
"function escA(s){return esc(s).replace(/'/g,'&#39;');}\n"
"function loadSnmpStr(){return j('/api/snmp').then(function(r){var c=$('snmpCard');if(!c||!r.d||!r.d.ok)return;var dis=IS_ADMIN?'':'disabled';\n"
" function row(l,k,v,tp,ph){return \"<div class='srow'><span class='sk'>\"+l+\"</span><input type='\"+tp+\"' data-snmp='\"+k+\"' data-k='snmp_\"+k+\"' data-orig='\"+escA(v)+\"' value='\"+escA(v)+\"' maxlength='32' placeholder='\"+ph+\"' \"+dis+\" oninput='setMark(this)'></div>\";}\n"
/* [26/11/20] 2열 묶음(카드 높이를 Communication 수준으로): Community|v3 User, sysContact|sysLocation, v3 Auth|v3 Priv(AES-128) */
" function pr(a,b){return \"<div class='spair'>\"+a+b+'</div>';}\n"
" c.insertAdjacentHTML('beforeend',pr(row('Community','community','','password',r.d.commDefault?'public - change!':'(unchanged)'),row('v3 User','v3user',r.d.v3user,'text',''))\n"
"  +pr(row('sysContact','contact',r.d.contact,'text',''),row('sysLocation','location',r.d.location,'text','e.g. B-2F MCC-3'))\n"
"  +pr(row('v3 Auth Password','v3auth','','password',r.d.v3auth?'(set) type to change':'(not set) 8~32'),row('v3 Priv Password','v3priv','','password',r.d.v3priv?'(set) type to change':'AES-128 (optional)'))\n"
"  +\"<div class='setnote' style='margin:6px 0 0'>ASCII only, max 32 &middot; v3 password 8~32 &middot; applied after reboot</div>\");\n"
" var vs=document.querySelector(\"#setBody select[data-k='snmp_ver']\");if(vs)vs.addEventListener('change',snmpVerDeps);togDeps($('setBody'));});}\n"
/* SNMP Version에 따른 잠금: v1/v2c → v3 칸 잠금, v3 only → Community 잠금 (SNMP OFF면 모두 잠금) */
"function snmpVerDeps(){var t=document.querySelector(\"#setBody button.tog[data-k='snmp']\"),s=document.querySelector(\"#setBody select[data-k='snmp_ver']\");if(!t||!s)return;\n"
" var on=IS_ADMIN&&t.value==='1',v=s.value;function lk(k,l){var e=document.querySelector(\"#setBody [data-k='\"+k+\"']\");if(e)e.disabled=l;}\n"
" lk('snmp_community',!on||v==='2');['snmp_v3proto','snmp_v3user','snmp_v3auth','snmp_v3priv'].forEach(function(k){lk(k,!on||v==='0');});}\n"
"function setMark(el){var v=(el.type==='checkbox')?(el.checked?'1':'0'):el.value;if((''+v)!==el.getAttribute('data-orig'))el.classList.add('chg');else el.classList.remove('chg');}\n"
"function setRes(m){$('setRes').textContent=m}\n"
"function saveSet(){var els=document.querySelectorAll('#setBody [data-addr]'),chg=[],sc={},ns=0;\n"
" els.forEach(function(el){var v=(el.type==='checkbox')?(el.checked?'1':'0'):el.value;if((''+v)!==el.getAttribute('data-orig'))chg.push({el:el,v:v});});\n"
" document.querySelectorAll('#setBody [data-snmp]').forEach(function(el){if(el.value!==el.getAttribute('data-orig')){sc[el.getAttribute('data-snmp')]=el.value;ns++;}});\n"
" if(!chg.length&&!ns){setRes('No changes');return;}if(!confirm((chg.length+ns)+' change(s). Save?'))return;setRes('Writing...');\n"
" var i=0;function wr(a,t,v){return jp('/api/setreg',{addr:a,type:t,val:v});}\n"
" function next(){if(i>=chg.length){j('/api/savecfg',{method:'POST'}).then(function(){setRes('Saved ('+(chg.length+ns)+')');reloadSet();});return;}\n"
"  var it=chg[i++],addr=+it.el.getAttribute('data-addr'),type=it.el.getAttribute('data-type');\n"
"  if(type==='str'){var nw=+(it.el.getAttribute('data-nw')||0),sv=it.v||'',k3=0;(function ns2(){if(k3>=nw){next();return;}var c0=sv.charCodeAt(k3*2)||0,c1=sv.charCodeAt(k3*2+1)||0;wr(addr+k3,'u16',(c0&255)|((c1&255)<<8)).then(function(){k3++;ns2();});})();}\n"
"  else if(type==='ip'){var p=(it.v||'0.0.0.0').split('.'),k=0;(function nip(){if(k>=4){next();return;}wr(addr+k,'u16',+(p[k]||0)).then(function(){k++;nip();});})();}\n"
"  else if(type==='float'){var wf=fToU16(+it.v||0),k2=0;(function nf(){if(k2>=2){next();return;}wr(addr+k2,'u16',wf[k2]).then(function(){k2++;nf();});})();}\n"
"  else{var scl=+(it.el.getAttribute('data-scale')||1);wr(addr,type,Math.round((+it.v||0)*scl)).then(function(rr){if(rr.s===403){setRes('Admin only');return;}next();});}}\n"
" if(!ns){next();return;}\n"
" jp('/api/snmp',sc).then(function(rr){if(!rr.d||!rr.d.ok){setRes('SNMP: '+((rr.d&&rr.d.error)||('error '+rr.s)));return;}next();});}\n"
/* setup: PT/CT/IO/Command */
"function decodeF(wds,idx,t){if(t==='u32')return((wds[idx]||0)|((wds[idx+1]||0)<<16))>>>0;if(t==='i16'){var v=wds[idx]||0;return v>32767?v-65536:v;}return wds[idx]||0;}\n"
"function grpCtl(f,addr,val){var sc=f.sc||1,dv=(sc!==1)?(val/sc):val,d=\"data-addr='\"+addr+\"' data-type='\"+f.t+\"' data-scale='\"+sc+\"' data-orig='\"+dv+\"'\",dis=IS_ADMIN?'':'disabled';\n"
" if(f.opt){var s=\"<select \"+d+' '+dis+\" onchange='setMark(this)'>\";for(var k in f.opt)s+=\"<option value='\"+k+\"'\"+((''+k)===(''+val)?' selected':'')+'>'+esc(f.opt[k])+'</option>';return s+'</select>';}\n"
" return \"<input type='number' \"+(sc!==1?(\"step='\"+(1/sc)+\"' \"):'')+d+\" value='\"+dv+\"' \"+dis+\" oninput='setMark(this)'>\";}\n"
"function loadGroup(kind){var cfg=(kind==='pt')?{base:7522,step:8,fields:PT_F,ti:'PT'}:{base:7594,step:16,fields:CT_F,ti:'CT'};\n"
" var _npt=NCH*3;\n"
" return j('/api/regs?addr='+cfg.base+'&n='+(cfg.step*_npt)).then(function(r){if(!r.d.ok){$('setBody').innerHTML=\"<p class='stub'>load error</p>\";return;}var wds=r.d.words,s,sb,so;\n"
"  var h;\n"
"  if(kind==='ct'){\n"
"   h=\"<div class='setgrid'>\";\n"
"   for(s=0;s<_npt;s++){sb=cfg.base+s*cfg.step;so=s*cfg.step;h+=\"<div class='setcard'><h3>CT #\"+(s+1)+'</h3>';cfg.fields.forEach(function(f){if(f.hid)return;h+=\"<div class='srow'><span class='sk'>\"+esc(f.l)+\"</span><span>\"+grpCtl(f,sb+f.o,decodeF(wds,so+f.o,f.t))+'</span></div>';});h+='</div>';}\n"
"   h+='</div>';$('setBody').innerHTML=h;sn('Save & Apply.');return;}\n"
"  h=\"<div class='settbl-wrap'><table class='settbl'><thead><tr><th>\"+cfg.ti+'</th>';cfg.fields.forEach(function(f){h+='<th>'+esc(f.l)+'</th>';});h+='</tr></thead><tbody>';\n"
"  for(s=0;s<_npt;s++){sb=cfg.base+s*cfg.step;so=s*cfg.step;h+=\"<tr><td class='rk'>#\"+(s+1)+'</td>';cfg.fields.forEach(function(f){h+='<td>'+grpCtl(f,sb+f.o,decodeF(wds,so+f.o,f.t))+'</td>';});h+='</tr>';}\n"
"  h+='</tbody></table></div>';$('setBody').innerHTML=h;sn('Save & Apply.');});}\n"
"function tgtOpts(id){var s=\"<select id='t_\"+id+\"' style='width:80px'><option value='0'>ALL</option>\";for(var t=1;t<=NCH;t++)s+=\"<option value='\"+t+\"'>#\"+t+'</option>';return s+'</select>';}\n"
"function loadCommand(){var gr={},od=[];CMDS.forEach(function(c){if(!gr[c.g]){gr[c.g]=[];od.push(c.g);}gr[c.g].push(c);});var h='';\n"
" od.forEach(function(g){h+=\"<div class='setcard'><h3>\"+g+'</h3>';var bt=gr[g].filter(function(c){return c.btn;});\n"
"  if(bt.length)h+=\"<div class='sysbtns'>\"+bt.map(function(c){return \"<button class='sysb \"+c.btn+\"' \"+(IS_ADMIN?'':'disabled')+\" onclick='runCmd(\"+CMDS.indexOf(c)+\")'>\"+SYSICO[c.btn]+esc(c.l)+'</button>';}).join('')+'</div>';\n"
"  gr[g].forEach(function(c){if(c.btn)return;var gi=CMDS.indexOf(c),id='c'+gi,ctl='';\n"
/* [26/11/20] Set Time: 24시간 텍스트 입력(datetime-local 은 OS 언어 따라 오전/오후 표시), 입력 한 줄 + [PC Time][⏰ Set Time](SV900) 한 줄 */
"  if(c.utc){h+=\"<div class='srow tsr'><span class='sk'>\"+c.l+\" <small style='font-weight:400'>(local, 24h)</small></span><input class='tsin' id='u_\"+id+\"' placeholder='YYYY-MM-DD HH:MM:SS' maxlength='19' \"+(IS_ADMIN?'':'disabled')+\">\"\n"
"   +\"<span class='tsbtns'><button class='btn' \"+(IS_ADMIN?'':'disabled')+\" onclick='pcNow(\"+gi+\")'>PC Time</button><button class='btn primary tsbtn' \"+(IS_ADMIN?'':'disabled')+\" onclick='runCmd(\"+gi+\")'>\"+CLKICO+\"Set Time</button></span></div>\";return;}\n"
"  if(c.tgt)ctl=tgtOpts(id);\n"
"  h+=\"<div class='srow'><span class='sk'>\"+c.l+\"</span><span style='display:flex;gap:8px;align-items:center'>\"+ctl+\"<button class='btn\"+(c.danger?' warn':'')+\"' \"+(IS_ADMIN?'':'disabled')+\" onclick='runCmd(\"+gi+\")'>Run</button></span></div>\";});\n"
/* Set Time 이 있는 카드에만 장비 시계. SNTP 주의는 SNTP 가 켜져 있을 때만(tmLoad 가 /api/general 의 sntp 값으로 표시) */
"  if(gr[g].some(function(c){return c.utc;}))h+=\"<div class='srow'><span class='sk'>Device <small id='devTz'></small></span><span class='sv' id='devNow'>-</span></div><div class='srow'><span class='sk'>Device (UTC)</span><span class='sv' id='devUtc'>-</span></div><div class='setnote' id='sntpNote' style='display:none'>SNTP is ON &mdash; the next sync will overwrite a manually set time.</div>\";\n"
"  h+='</div>';});\n"
" if(IS_ADMIN)h+=\"<div class='setcard'><h3>Firmware Update</h3><div class='srow'><span class='sk'>File (.bin)</span><span style='display:flex;gap:8px;align-items:center'><input type='file' id='fwFile' accept='.bin' style='display:none' onchange='fwFileSel()'><button class='btn' \"+(IS_ADMIN?'':'disabled')+\" onclick='fwPick()'>Choose File</button><span id='fwFName' style='color:var(--muted)'>No file selected</span></span></div><div class='srow'><span class='sk'>Status</span><span class='sv' id='fwStat'>-</span></div><div class='srow'><span></span><span style='display:flex;gap:8px'><button class='btn' \"+(IS_ADMIN?'':'disabled')+\" onclick='fwUpload()'>Upload</button><button class='btn warn' id='fwApplyBtn' disabled onclick='fwApply()'>Apply &amp; Reboot</button><button class='btn' onclick='fwClear()'>Clear</button></span></div></div>\";\n"
/* [26/11/20] Test Mode 카드(admin) — Configuration Metering 에서 옮김. 값은 /api/general card 7, 저장은 tmSave */
" if(IS_ADMIN)h+=\"<div class='setcard' id='tmCard'><h3>Test Mode</h3><div id='tmBody'><p class='stub'>loading...</p></div><div class='srow'><span></span><button class='btn primary' onclick='tmSave()'>Save</button></div><div class='setnote'>Outputs <b>random test data instead of measured values</b>. Applies after reboot &mdash; keep OFF in the field.</div></div>\";\n"
" h+=\"<div class='setcard'><h3>System Status</h3><div class='sstg'>\"+SYSST.map(function(l,k){return \"<div><span class='sk' title='\"+l+\"'>\"+l+\"</span><span class='sv' id='ss\"+k+\"'>-</span></div>\";}).join('')\n"
"  +FSST.map(function(l,k){return \"<div><span class='sk' title='\"+l+\"'>\"+l+\"</span><span class='sv' id='fs\"+k+\"'>-</span></div>\";}).join('')+'</div></div>';\n"
/* [26/11/19] 사이드바 로고 변경(SV900 'Change Logo') — PNG/JPG/GIF/WEBP ≤64KB, SVG 제외. 기본=글자 'SV300' */
" if(IS_ADMIN)h+=\"<div class='setcard'><h3>Sidebar Logo</h3><div class='srow'><span class='sk'>Current</span><span class='lgpv' id='lgPv'></span></div><div class='srow'><span class='sk'>File</span><span style='display:flex;gap:8px;align-items:center'><input type='file' id='lgFile' accept='image/png,image/jpeg,image/gif,image/webp' style='display:none' onchange='lgSel()'><button class='btn' onclick='lgPick()'>Choose File</button><span id='lgName' style='color:var(--muted)'>No file selected</span></span></div><div class='srow'><span class='sk'>Status</span><span class='sv' id='lgStat'>-</span></div><div class='srow'><span></span><span style='display:flex;gap:8px'><button class='btn primary' onclick='lgUp()'>Upload</button><button class='btn' onclick='lgReset()'>Default (Text)</button></span></div><div class='setnote'>PNG, JPG, GIF, WEBP &middot; max 64 KB &middot; shown at the top of the sidebar (height 40 px).</div></div>\";\n"
" $('mBody').innerHTML=\"<div class='setgrid adm'>\"+h+'</div>';$('mNote').textContent=IS_ADMIN?'Reboot/Init.':'Viewer: no execute.';logoSet(LOGO_V);tmLoad();\n"
" $('mBody').querySelectorAll('.tsin').forEach(function(e){e.value=fdt(new Date());});devNow();}\n"
/* 로고: LOGO_V=0 이면 글자, 아니면 /api/logo?v=버전(버전이 바뀔 때만 다시 받음). 이미지 실패 시 글자로 */
/* [26/11/20] Administration Test Mode 카드 — /api/general 의 card 7 항목을 ctlOf 로 그리고, 바뀐 값만 setreg 후 savecfg(7799). 부팅 시 반영 */
"function tmLoad(){var b=$('tmBody');j('/api/general').then(function(r){if(!r.d||!r.d.ok){if(b)b.innerHTML=\"<p class='stub'>load error</p>\";return;}\n"
" var sn=r.d.fields.filter(function(f){return f.k==='sntp';})[0],ne=$('sntpNote');if(ne)ne.style.display=sn&&+sn.val?'':'none';if(!b)return;\n"
" b.innerHTML=r.d.fields.filter(function(f){return f.card===7;}).map(function(f){return \"<div class='srow'><span class='sk'>\"+esc(f.label)+'</span>'+ctlOf(f)+'</div>';}).join('');togDeps(b);}).catch(function(){b.innerHTML=\"<p class='stub'>load error</p>\";});}\n"
"function tmSave(){var c=[],i=0;document.querySelectorAll('#tmBody [data-addr]').forEach(function(el){if((''+el.value)!==el.getAttribute('data-orig'))c.push(el);});if(!c.length){mRes('No changes');return;}\n"
" (function nx(){if(i>=c.length){j('/api/savecfg',{method:'POST'}).then(function(){mRes('Test Mode saved - reboot to apply');tmLoad();});return;}var el=c[i++];jp('/api/setreg',{addr:+el.getAttribute('data-addr'),type:'u16',val:+el.value||0}).then(nx);})();}\n"
"var LOGO_V=0;\n"
"function logoSet(v){LOGO_V=v;var b=$('sbrand'),p=$('lgPv');if(b)b.innerHTML=v?`<img src='/api/logo?v=${v}' alt='logo' onerror='logoSet(0)'>`:\"<span class='sbtxt'>SV300</span>\";if(p&&b)p.innerHTML=b.innerHTML;}\n"
"function logoLoad(){return j('/api/logoinfo').then(function(r){logoSet(r.d&&r.d.logo?r.d.v:0);}).catch(function(){});}\n"
"function lgPick(){$('lgFile').click();}\n"
"function lgMsg(m,bad){var e=$('lgStat');if(!e)return;e.textContent=m;e.style.color=bad===undefined?'':(bad?'var(--bad)':'var(--ok)');}\n"
"function lgSel(){var f=$('lgFile').files[0];$('lgName').textContent=f?f.name+' ('+Math.ceil(f.size/1024)+' KB)':'No file selected';lgMsg('-');}\n"
"function lgUp(){var f=$('lgFile').files[0];if(!f){lgMsg('Select an image file',1);return;}\n"
" if(['image/png','image/jpeg','image/gif','image/webp'].indexOf(f.type)<0){lgMsg('PNG, JPG, GIF, WEBP only',1);return;}if(f.size>65536){lgMsg('Too large (max 64 KB)',1);return;}\n"
" lgMsg('uploading...');fetch('/api/logo',{method:'POST',headers:{'Content-Type':'application/octet-stream'},body:f}).then(function(rs){return rs.json().catch(function(){return{};});})\n"
"  .then(function(d){if(d&&d.ok){logoSet(d.v);lgMsg('Logo changed',0);}else{lgMsg('Failed'+(d&&d.error?': '+d.error:''),1);logoLoad();}}).catch(function(){lgMsg('Upload error',1);logoLoad();});}\n"
"function lgReset(){if(!confirm('Restore the default text logo?'))return;jp('/api/logoreset',{}).then(function(r){if(r.d&&r.d.ok){logoSet(0);lgMsg('Default restored',0);}else lgMsg('Failed',1);});}\n"
/* 장비 시계 — 맵 @0 의 u32(로컬 epoch). 푸터 시각은 브라우저 것이라 장비가 몇 시로 아는지는 여기서만 보인다 */
"function devNow(){var e=$('devNow');if(!e)return Promise.resolve();return j('/api/regs?addr=0&n=2').then(function(r){if(!r.d||!r.d.ok)return;$('devTz').textContent='('+tzs()+')';devSet(r.d.words[0]+r.d.words[1]*65536);}).catch(function(){});}\n"
/* [26/11/20] 장비 시계는 UTC 저장 · 화면은 로컬(+Timezone). 어느 기준인지 보이도록 시간대 표기 */
"function tzs(){var a=Math.abs(TZ);return 'UTC'+(TZ<0?'-':'+')+p2(Math.floor(a/60))+':'+p2(a%60);}\n"
"function pcNow(gi){var e=$('u_c'+gi);if(e)e.value=fdt(new Date());}\n"
"var CLKICO=\"<svg viewBox='0 0 24 24'><circle cx='12' cy='12' r='9'/><path d='M12 7v5l3 2'/></svg>\";\n"
"function tpToggle(e){e.stopPropagation();var p=$('tpop');p.classList.toggle('open');if(p.classList.contains('open')){$('tpSet').disabled=!IS_ADMIN;tpRef();}}\n"
"document.addEventListener('click',function(){var p=$('tpop');if(p)p.classList.remove('open');});\n"
"function tpRef(){j('/api/regs?addr=0&n=2').then(function(r){if(!r.d||!r.d.ok)return;devSet(r.d.words[0]+r.d.words[1]*65536);}).catch(function(){});}\n"
"function tpSet(){if(!IS_ADMIN){alert('Admin only');return;}var n=new Date();if(!confirm('Set device time to PC time '+fdt(n)+' ?'))return;\n"
" jp('/api/setreg',{addr:7788,type:'u32',val:Math.floor(n.getTime()/1000)}).then(function(r){if(r.s===403){alert('Admin only');return;}if(!r.d||!r.d.ok){alert('Set Time failed');return;}tpRef();devNow();});}\n"
"function fwClear(){var fi=$('fwFile');if(fi)fi.value='';fwFileSel();}\n"
"function mRes(m){$('mRes').textContent=m}\n"
"function waitReboot(){var tr=0;setTimeout(function pl(){tr++;fetch('/api/me',{cache:'no-store'}).then(function(){location.reload();}).catch(function(){if(tr<40)setTimeout(pl,2000);else location.reload();});},8000);}\n"
"function cmdDone(r,c){if(r.s===403){alert('Admin only');return;}if(!r.d.ok){alert('Command failed');return;}mRes(c.l+' done');if(c.utc)devNow();if(c.note==='reboot'){$('mNote').textContent='Rebooting...';waitReboot();}}\n"
"function fwPick(){$('fwFile').click();}\n"
"function fwFileSel(){var fi=$('fwFile'),n=(fi&&fi.files&&fi.files[0])?fi.files[0].name:'No file selected';$('fwFName').textContent=n;var ab=$('fwApplyBtn');if(ab)ab.disabled=true;var e=$('fwStat');if(e){e.textContent='-';e.style.color='';}}\n"
"function fwUpload(){if(!IS_ADMIN){alert('Admin only');return;}var fi=$('fwFile'),f=fi&&fi.files&&fi.files[0];if(!f){alert('Select a .bin file');return;}var e=$('fwStat');e.textContent='uploading '+((f.size/1024)|0)+' KB...';e.style.color='';fetch('/api/fwupload',{method:'POST',headers:{'Content-Type':'application/octet-stream'},body:f}).then(function(rs){return rs.json().then(function(d){return{s:rs.status,d:d};},function(){return{s:rs.status,d:null};});}).then(function(r){if(r.s===403){e.textContent='Admin only';e.style.color='var(--bad)';return;}var ab=$('fwApplyBtn');if(r.d&&r.d.ok&&r.d.valid){e.textContent='uploaded & valid, '+((r.d.size/1024)|0)+' KB';e.style.color='var(--ok)';if(ab)ab.disabled=false;}else{e.textContent='failed'+(r.d&&r.d.error?': '+r.d.error:'')+(r.d&&r.d.err!==undefined&&r.d.err!==0?' (sign err '+r.d.err+')':'');e.style.color='var(--bad)';if(ab)ab.disabled=true;}}).catch(function(){e.textContent='upload error';e.style.color='var(--bad)';});}\n"
"function fwApply(){if(!IS_ADMIN){alert('Admin only');return;}if(!confirm('Apply uploaded usrApp.bin and reboot?\\nDevice will reflash firmware via bootloader.'))return;$('mNote').textContent='Validating firmware...';jp('/api/fwapply',{}).then(function(r){if(r.s===403){alert('Admin only');$('mNote').textContent='';return;}if(!r.d.ok){alert('Apply failed (err '+(r.d.err!==undefined?r.d.err:'?')+').\\nUpload a valid usrApp.bin first.');$('mNote').textContent='';return;}$('mNote').textContent='Firmware apply: rebooting & flashing...';waitReboot();});}\n"
/* Feeder */
"function fbadge(w){return `<span class='wb'>${WM[w]||('mode '+w)}</span>`;}\n"
"var lastFeed=null,fSel=1;try{fSel=+localStorage.getItem('fsel')||1;}catch(e){}\n"
"function fCls(f){return !f.reg?'un':(f.cb?'on':'off');}\n"
"function fTiles(list){return list.map(function(f){var c=fCls(f);return `<div class='fsb ${c}${f.n===fSel?' sel':''}'${f.reg?` onclick='fPick(${f.n})'`:''}><b>${f.n}</b><span>${c==='on'?'On':c==='off'?'Off':'Unregistered'}</span></div>`;}).join('');}\n"
"function fPick(k){fSel=k;try{localStorage.setItem('fsel',k);}catch(e){}if(lastFeed)fRender(lastFeed);}\n"
/* 표 한 행: 단상 피더(vph>=0)는 해당 상만, 나머지 상은 '-'. tot 를 주면 합계/단일값 행 */
"function fRow(lb,u,f,arr,d,tot){var ps=f.vph>=0?[f.vph]:[0,1,2],c=['-','-','-'],a=tot,s=0;\n"
" if(arr){ps.forEach(function(k){c[k]=n(arr[k],d);s+=(arr[k]==null)?NaN:arr[k];});if(a===undefined)a=n(s/ps.length,d);}\n"
" return `<tr><td class='pk'>${lb}${u?` <small>(${u})</small>`:''}</td><td>${a}</td><td>${c[0]}</td><td>${c[1]}</td><td>${c[2]}</td></tr>`;}\n"
"function fMeas(f){var h=`<table class='ftbl'><tr><th>Item</th><th>Avg / Total</th><th>L1</th><th>L2</th><th>L3</th></tr>`;\n"
" h+=fRow('Phase V','V',f,f.u,1)+(f.vph<0?fRow('Line V','V',f,f.upp,1):'')+fRow('Current','A',f,f.i,2)+fRow('THD-U','%',f,f.thdu,1)+fRow('THD-I','%',f,f.thdi,1)+fRow('TDD-I','%',f,f.tddi,1);\n"
" h+=fRow('P','kW',f,null,2,n(f.p,2))+fRow('Q','kVar',f,null,2,n(f.q,2))+fRow('S','kVA',f,null,2,n(f.s,2))+fRow('PF','',f,null,3,n(f.pf,3))+fRow('Frequency','Hz',f,null,2,n(f.freq,2));\n"
" if(f.vph<0)h+=fRow('Ig','A',f,null,2,n(f.ig,2))+fRow('U-unb','%',f,null,1,n(f.uunb,1))+fRow('I-unb','%',f,null,1,n(f.iunb,1));\n"
" return h+'</table>';}\n"
/* SV900 형식: Import / Export / Total(I+E) / Net(I-E, 순전력량 — SV900 'Cal Sum') */
"function fEgy(f){function r(k,v){return `<div class='r'><span>${k}</span><b>${n(v,2)}</b></div>`;}function g(t,i,e){return `<div class='egyb'><h4>${t}</h4>${r('Import',i)}${r('Export',e)}${r('Total (I+E)',(i==null||e==null)?null:i+e)}${r('Net (I&minus;E)',(i==null||e==null)?null:i-e)}</div>`;}\n"
" return `<div class='egyg'>${g('Active (kWh)',f.kwh,f.kwh_e)}${g('Reactive (kvarh)',f.kvarh_i,f.kvarh_e)}<div class='egyb'><h4>Apparent (kVAh)</h4>${r('Total',f.kvah)}</div></div>`;}\n"
/* 선택 피더가 미등록이면 첫 등록 피더로. SELECTED 줄에 Feeder↔칩/CT 배정 표시 */
"function fRender(list){var f=list.filter(function(x){return x.n===fSel&&x.reg;})[0];if(!f){f=list.filter(function(x){return x.reg;})[0];if(f)fSel=f.n;}\n"
" $('fsg').innerHTML=fTiles(list);\n"
" if(!f){$('fsel').innerHTML='';$('fmeas').innerHTML=\"<p class='stub'>No registered feeder</p>\";$('fegy').innerHTML='';return;}\n"
" $('fsel').innerHTML=`SELECTED <span class='wb'>Feeder ${f.n}</span>${fbadge(f.wiring)}<span class='wb'>CH${f.ch}${f.ct?' / CT'+f.ct:''}</span>`;\n"
" $('fmeas').innerHTML=fMeas(f);$('fegy').innerHTML=fEgy(f);$('fph').innerHTML=fPhase(f);}\n"
/* [26/11/19] 벡터도 — SV900 CanvasAngle 형식: 밝은 원·점선 동심원(1/3·2/3)·30° 방사선, 60° 간격 보라 각도,
   색 U1 회색·U2 주황·U3 하늘 / I1 slate·I2 빨강·I3 파랑, 실선 + 열린 화살촉 + 끝에 이름, 범례·크기표·In 벡터 없음.
   길이: 전압 0.85R×|U|/max(U), 전류 0.5R×|I|/max(I) (끝 이름이 바깥 각도 표기와 겹치지 않게). 단상 피더는 다른 상 길이 0 → 생략 */
"var PH9=['#6B7280','#F97316','#67BFFF','#1E293B','#FA4949','#2563EB'];\n"
"function ph9(f){var c=140,R=108,lt=document.documentElement.getAttribute('data-theme')==='light',bg=lt?'#E5E7EB':'#F3F4F6',ln=lt?'#9CA3AF':'#E5E7EB',k,a,r,v=[];\n"
" var s=`<svg class='ph9' viewBox='0 0 280 280'><circle cx='${c}' cy='${c}' r='${R}' fill='${bg}' stroke='${ln}' stroke-width='1.2' stroke-dasharray='5,3'/>`;\n"
" for(k=1;k<3;k++)s+=`<circle cx='${c}' cy='${c}' r='${(R*k/3).toFixed(1)}' fill='none' stroke='${ln}' stroke-width='1.2' stroke-dasharray='5,3'/>`;\n"
" for(a=0;a<360;a+=30){r=a*Math.PI/180;s+=`<line x1='${c}' y1='${c}' x2='${(c+R*Math.cos(r)).toFixed(1)}' y2='${(c-R*Math.sin(r)).toFixed(1)}' stroke='${ln}' stroke-width='1.2' stroke-dasharray='5,3'/>`;\n"
"  if(a%60===0)s+=`<text x='${(c+(R+18)*Math.cos(r)).toFixed(1)}' y='${(c-(R+18)*Math.sin(r)+3).toFixed(1)}' text-anchor='middle' font-size='10' fill='#8470FF'>${a}&deg;</text>`;}\n"
" var um=Math.max.apply(null,f.u.map(function(x){return Math.abs(x)||0;}))||1,im=Math.max.apply(null,f.i.map(function(x){return Math.abs(x)||0;}))||1;\n"
" for(k=0;k<3;k++)v.push([f.uang[k],R*0.85*Math.abs(f.u[k])/um,'U'+(k+1),PH9[k]]);for(k=0;k<3;k++)v.push([f.iang[k],R*0.5*Math.abs(f.i[k])/im,'I'+(k+1),PH9[3+k]]);\n"
" v.forEach(function(q){var L=q[1];if(!(L>0.5))return;var t=q[0]*Math.PI/180,dx=Math.cos(t),dy=-Math.sin(t),x=c+L*dx,y=c+L*dy,bx=x-8*dx,by=y-8*dy,px=-dy*4,py=dx*4;\n"
"  s+=`<path d='M${c},${c}L${x.toFixed(1)},${y.toFixed(1)}M${(bx+px).toFixed(1)},${(by+py).toFixed(1)}L${x.toFixed(1)},${y.toFixed(1)}L${(bx-px).toFixed(1)},${(by-py).toFixed(1)}' stroke='${q[3]}' stroke-width='2.6' fill='none' stroke-linecap='square'/>`;\n"
"  s+=`<text x='${(x+11*dx).toFixed(1)}' y='${(y+11*dy+4).toFixed(1)}' text-anchor='middle' font-size='11' font-weight='700' fill='${q[3]}'>${q[2]}</text>`;});\n"
" return s+`<circle cx='${c}' cy='${c}' r='2.2' fill='#333'/></svg>`;}\n"
"function fPhase(f){return `<div class='ph9w'>${ph9(f)}</div>`;}\n"
/* 읽기 실패: 상태 칸·배정은 유지하고 계측값만 '----' */
"function fErr(){$('fstat').className='bad';$('fstat').innerHTML='&#9679; read error';if(lastFeed)fRender(lastFeed.map(function(x){var o={};for(var k in x)o[k]=(['n','wiring','reg','cb','ch','ct','vph'].indexOf(k)>=0)?x[k]:nv(x[k]);return o;}));}\n"
"function loadFeeder(){return j('/api/feeders').then(function(r){\n"
" if(!r.d.ok){fErr();return;}\n"
" $('fstat').className='on';$('fstat').innerHTML='&#9679; live &#8635; 1s';lastFeed=r.d.feeders;fRender(lastFeed);\n"
" }).catch(fErr);}\n"
/* Channel */
"var chTabCur='meter',CHN=[{n:1},{n:2},{n:3}];\n"
/* [26/11/20] 상별 색 = SV900 Waveform/Harmonics(Tailwind violet-500·sky-500·lime-500) */
"var harmOpt='pv',harmView='chart',pqT=0,wvCh=1,PCOL=['#8470FF','#67BFFF','#84cc16'];\n"
/* 메뉴(그룹)별 탭 묶음 — SV900 사이드바 구성. 탭이 1개뿐이면(Report) 탭 바를 숨긴다. chLast: 그룹별 마지막 탭 */
"var CHG={meter:{t:'Meter',tabs:['meter','phase','energy','minmax','demand']},pq:{t:'Power Quality',tabs:['harmonics','waveform']},evt:{t:'Alarm / Event',tabs:['alarm','event']},rpt:{t:'Report',tabs:['report']}},chGrp='meter',chLast={};\n"
"function chEnter(g){var G=CHG[g]||CHG.meter;chGrp=CHG[g]?g:'meter';$('chTitle').textContent=G.t;\n"
" ['meter','phase','minmax','harmonics','waveform','report','energy','demand','alarm','event'].forEach(function(x){var e=$('ct-'+x);if(e)e.style.display=G.tabs.indexOf(x)>=0?'':'none';});\n"
" $('chTabs').style.display=G.tabs.length>1?'':'none';chSetTab(chLast[chGrp]||G.tabs[0]);}\n"
"function chSetTab(t){chTabCur=t;pqT=0;chLast[chGrp]=t;egyEd=0;['meter','phase','minmax','harmonics','waveform','report','energy','demand','alarm','event'].forEach(function(x){var e=$('ct-'+x);if(e)e.className='gp-tab'+(x===t?' on':'');});var cc=$('chctl');if(cc)cc.style.display=(t==='harmonics')?'flex':'none';syncHv();$('chbody').innerHTML=\"<p class='stub'>loading...</p>\";pollLoop();}\n"
"function chStat(ok){var e=$('chstat');if(e){var pq=chTabCur==='harmonics'||chTabCur==='waveform';e.className='ph2 '+(ok?'on':'bad');e.innerHTML=ok?(pq?'&#9679; updated '+fdt(new Date()).slice(11)+' &#8635; 5s':'&#9679; live &#8635; 1s'):'&#9679; read error';}}\n"
"function chFail(){chStat(false);var b=$('chbody');if(b&&b.innerHTML.indexOf('loading')>=0)b.innerHTML=\"<p class='stub'>read error - retrying...</p>\";}\n"
"function chCards(list,fn){var h=\"<div class='chgrid'>\";list.forEach(function(x){h+=`<div class='chcard'><div class='chh'>CH${x.n}${x.wiring!==undefined?' '+fbadge(x.wiring):''}</div>${fn(x)}</div>`;});return h+'</div>';}\n"
"var lastCh=null;\n"
"function nv(o){if(Array.isArray(o))return o.map(nv);if(o&&typeof o==='object'){var r={};for(var k in o)r[k]=nv(o[k]);return r;}return(typeof o==='number')?null:o;}\n"
"function chBlank(list){return(list||[]).map(function(x){var o={};for(var k in x)o[k]=(k==='n'||k==='wiring')?x[k]:nv(x[k]);return o;});}\n"
"function chErr(fn){chStat(false);if(lastCh)$('chbody').innerHTML=chCards(chBlank(lastCh),fn);else{var b=$('chbody');if(b&&b.innerHTML.indexOf('loading')>=0)b.innerHTML=\"<p class='stub'>read error - retrying...</p>\";}}\n"
"function r4(nm,a,d){return `<tr><td class='rk'>${nm}</td><td>${n(a[0],d)}</td><td>${n(a[1],d)}</td><td>${n(a[2],d)}</td><td>${n(a[3],d)}</td></tr>`;}\n"
"function r3(nm,a,d){return `<tr><td class='rk'>${nm}</td><td>${n(a[0],d)}</td><td>${n(a[1],d)}</td><td>${n(a[2],d)}</td><td></td></tr>`;}\n"
"function rs(nm,v,d){return `<tr><td class='rk'>${nm}</td><td></td><td></td><td></td><td>${n(v,d)}</td></tr>`;}\n"
"function bMeter(x){var h=\"<table class='ctbl mtbl'><tr><th></th><th>L1</th><th>L2</th><th>L3</th><th>Total/Avg</th></tr>\";\n"
" h+=rs('Frequency (Hz)',x.freq,2)+rs('Temp (&deg;C)',x.temp,1)+r4('U (V)',x.u,1)+r4('U L-L (V)',x.upp,1);\n"
" h+=rs('U unbal Uu (%)',x.uu,2)+rs('U unbal Uo (%)',x.uo,2);\n"
" h+=rs('U Zero Seq Mag',x.uzs[0],2)+rs('U Zero Seq Ang',x.uzs[1],1)+rs('U Pos Seq Mag',x.ups[0],2)+rs('U Pos Seq Ang',x.ups[1],1)+rs('U Neg Seq Mag',x.uns[0],2)+rs('U Neg Seq Ang',x.uns[1],1);\n"
" h+=r3('Angle U (&deg;)',x.uang,1)+r3('U UnderDev (%)',x.uundev,1)+r3('U OverDev (%)',x.uovdev,1);\n"
" h+=r4('I (A)',x.i,2)+rs('I total (A)',x.itot,2)+rs('In meas (A)',x.in,2)+rs('In calc (A)',x.isum,2)+rs('Ig (A)',x.ig,2);\n"
" h+=rs('I Zero Seq Mag',x.izs[0],2)+rs('I Zero Seq Ang',x.izs[1],1)+rs('I Pos Seq Mag',x.ips[0],2)+rs('I Pos Seq Ang',x.ips[1],1)+rs('I Neg Seq Mag',x.ins[0],2)+rs('I Neg Seq Ang',x.ins[1],1);\n"
" h+=r3('Angle I (&deg;)',x.iang,1)+rs('I unbal Iu (%)',x.iu,2)+rs('I unbal Io (%)',x.io,2);\n"
" h+=r4('P (kW)',x.p,2)+r4('fP (kW)',x.fp,2)+r4('Q (kVar)',x.q,2)+r4('fQ (kVar)',x.fq,2)+r4('S (kVA)',x.s,2)+r4('fS (kVA)',x.fs,2);\n"
" h+=r4('PF',x.pf,3)+r4('dPF',x.dpf,3)+r4('Deformed D (kW)',x.d,2)+r4('Power Angle (&deg;)',x.pang,1);\n"
" h+=r3('THD V (%)',x.thdu,2)+r3('THD V L-L (%)',x.thdupp,2)+r3('CF V',x.cfu,2)+r3('CF V L-L',x.cfupp,2);\n"
" h+=r3('THD I (%)',x.thdi,2)+r3('TDD I (%)',x.tddi,2)+r3('K-Factor I',x.kfi,2)+r3('CF I',x.cfi,2);\n"
" h+=r4('fU (V)',x.fu,1)+r4('fI (A)',x.fi,2);\n"
" return h+'</table>';}\n"
/* [26/11/19] Channel Phase 벡터도도 Feeder 와 같은 SV900 형식(ph9). 아래 크기·각도 표는 유지 */
"function bPhase(x){var h=\"<div class='ph9w' style='margin-bottom:10px'>\"+ph9(x)+\"</div><table class='ctbl'><tr><th></th><th>L1</th><th>L2</th><th>L3</th><th></th></tr>\";\n"
" h+=r3('U mag (V)',x.u,1)+r3('U angle (&deg;)',x.uang,1)+r3('I mag (A)',x.i,2)+r3('I angle (&deg;)',x.iang,1);return h+'</table>';}\n"
"function bMm(x){var h=clrBtn('clrMinmax',x.n)+`<div class='cmeta'>Reset: ${ts2(x.reset_ts)}</div><table class='ctbl mmtbl'><tr><th>Metric</th><th></th><th>Value</th><th>Time</th></tr>`;\n"
" x.m.forEach(function(m){h+=`<tr><td class='rk' rowspan='2'>${m.nm}</td><td class='mk'>Max</td><td>${n(m.mx,2)}</td><td class='ts'>${ts2(m.mxt)}</td></tr><tr><td class='mk'>Min</td><td>${n(m.mn,2)}</td><td class='ts'>${ts2(m.mnt)}</td></tr>`;});return h+'</table>';}\n"
"function bEgyNow(x,ed){var C=[['import_kwh','Imp kWh'],['export_kwh','Exp kWh'],['import_kvarh','Imp kVarh'],['export_kvarh','Exp kVarh'],['kvah','kVAh']];\n"
" var h=\"<table class='ctbl hsm'><tr><th></th>\";C.forEach(function(c){h+='<th>'+c[1]+'</th>';});h+='</tr>';\n"
" x.periods.forEach(function(pr,pi){h+=`<tr><td class='rk' colspan='6' style='color:var(--accent)'>${pr.name}</td></tr>`;pr.groups.forEach(function(g,gi){h+=`<tr><td class='rk'>${g.name}</td>`;C.forEach(function(c,ti){var v=g[c[0]];if(ed){var a=240+pi*48+gi*12+ti*2+(x.n-1)*10000;h+=\"<td><input class='ein' data-a='\"+a+\"' data-o='\"+n(v,1)+\"' value='\"+n(v,1)+\"' style='width:58px'></td>\";}else h+='<td>'+n(v,1)+'</td>';});h+='</tr>';});});return h+'</table>';}\n"
"function bEgyLog(lg){var h=`<div class='hsub'>Hourly kWh (This ${n(lg.this_total,1)} / Last ${n(lg.last_total,1)})</div><table class='ctbl hsm'><tr><th>H</th><th>This</th><th>Last</th></tr>`;\n"
" for(var k=0;k<24;k++){h+=`<tr><td class='rk'>${k}</td><td>${n(lg.this[k],2)}</td><td>${n(lg.last[k],2)}</td></tr>`;}return h+'</table>';}\n"
"function drawDemand(id,vals,peak){var cv=$(id);if(!cv)return;var w=cv.clientWidth||300;cv.width=w;cv.height=200;var g=cv.getContext('2d'),pl=36,pb=18,pt=10,nn=96,ymax=(peak>0?peak:1)*1.15,i;\n"
" var gy=function(v){return 200-pb-(v/ymax)*(200-pt-pb);};g.clearRect(0,0,w,200);\n"
" g.strokeStyle='rgba(128,140,155,.25)';g.fillStyle='#8b9bb0';g.font='8px sans-serif';\n"
" for(var s=0;s<=4;s++){var yv=ymax*s/4,y=gy(yv);g.beginPath();g.moveTo(pl,y);g.lineTo(w,y);g.stroke();g.fillText(yv.toFixed(yv<10?1:0),2,y+3);}\n"
" var slot=(w-pl)/nn,bw=slot>1.5?slot*0.7:slot,y0=200-pb;\n"
" for(i=0;i<nn;i++){var v=vals[i]||0;g.fillStyle=(peak>0&&v>=peak-1e-6)?'#ef4444':'rgba(59,130,246,.65)';g.fillRect(pl+i*slot,gy(v),bw,y0-gy(v));}\n"
" g.fillStyle='#8b9bb0';[0,6,12,18,24].forEach(function(hh){g.fillText(hh+'h',pl+hh*4*slot-4,199);});}\n"
/* Waveform / Report(EN50160+ITIC) / Monthly */
/* [26/11/20] SV900 Waveform: 0 중심 대칭 Y축(±눈금), X축 샘플 0~160(20 간격), 3상 선 2px */
"function drawLines(id,series){var cv=$(id);if(!cv)return;var w=cv.clientWidth||300,H=260;cv.width=w;cv.height=H;var g=cv.getContext('2d'),pl=50,pb=22,pt=8,L=series[0].length,mx=0,si,k;\n"
" for(si=0;si<3;si++)for(k=0;k<L;k++){var a=Math.abs(series[si][k]);if(a>mx)mx=a;}if(!(mx>0))mx=1;\n"
" var st=nstep(mx/2),top=st*Math.ceil(mx/st),dp=st<0.01?3:st<0.1?2:st<1?1:0,ch=H-pt-pb,Y=function(v){return pt+ch/2-v/top*ch/2;},X=function(k){return pl+(w-pl-10)*k/L;};\n"
" g.clearRect(0,0,w,H);g.font='10px sans-serif';g.lineWidth=1;\n"
" for(var q=-top;q<=top+st/2;q+=st){var y=Math.round(Y(q))+.5;g.strokeStyle='rgba(128,140,155,.25)';g.beginPath();g.moveTo(pl,y);g.lineTo(w,y);g.stroke();g.fillStyle='#8b9bb0';g.textAlign='right';g.fillText((Math.abs(q)<st/2?0:q).toFixed(dp),pl-6,y+3);}\n"
" g.textAlign='center';for(k=0;k<=L;k+=20)g.fillText(k,X(k),H-6);g.textAlign='left';\n"
" for(si=0;si<3;si++){g.strokeStyle=PCOL[si];g.lineWidth=2;g.lineJoin='round';g.beginPath();for(k=0;k<L;k++){var x=X(k),y=Y(series[si][k]);if(k===0)g.moveTo(x,y);else g.lineTo(x,y);}g.stroke();}}\n"
"var WLG=\"<div class='wlg'>\"+['L1','L2','L3'].map(function(l,i){return \"<span><i style='border-color:\"+PCOL[i]+\"'></i>\"+l+'</span>';}).join('')+'</div>';\n"
"function wvTabs(){var h=\"<div class='gp-tabs gp-sub'>\";for(var c=1;c<=NCH;c++)h+=\"<a class='gp-tab\"+(c===wvCh?' on':'')+\"' onclick='wvSel(\"+c+\")'>CH\"+c+'</a>';return h+'</div>';}\n"
"function wvSel(c){wvCh=c;pqT=0;$('chbody').innerHTML=wvTabs()+\"<p class='stub'>loading...</p>\";pollLoop();}\n"
"var EN_ROWS=[['Frequency Variation 1','(+1%~-1%),99.5%/Wk',99.5],['Frequency Variation 2','(+4%~-6%),100%/Wk',100],['Voltage Variation 1','(+10%~-10%),95%/Wk',95],['Voltage Variation 2','(+10~-15%),100%/Wk',100],['Voltage Unbalance','(<2%),100%/Wk',100],['THD','(<8%),95%/Wk',95],['Harmonics','(0.5%~6%),95%/Wk',95],['Plt','(1),95%/Wk',95]],EN_INFO=['Voltage Sag','Voltage Swell','Short Interruption','Signaling Volt.'];\n"
"function passOf(v,thr){var ok=true,any=false,i;for(i=0;i<3;i++){if(v[i]!=null){any=true;if(v[i]<thr)ok=false;}}return (any&&ok)?1:0;}\n"
"function enNv(v){return (v==null)?'-':Number(v).toFixed(1);}\n"
"var rptWk=0;function rwkSync(){[0,1].forEach(function(k){var e=$('rw'+k);if(e)e.className='btn'+(k===rptWk?' primary':'');});}\n"
"function rptSel(k){rptWk=k;rwkSync();$('rp1').innerHTML=\"<p class='stub'>loading...</p>\";pollLoop();}\n"
"function bReport(x){var okAll=x.rows.every(function(r,ri){return passOf(r.v,EN_ROWS[ri][2])===1;});\n"
" var h=`<div class='cmeta'>${ts2(x.start)} ~ ${ts2(x.end)} · <span class='enb ${okAll?'pass':'fail'}'>${okAll?'Compliant':'Non-compliant'}</span></div><table class='ctbl hsm'><tr><th>Parameter</th><th>L1</th><th>L2</th><th>L3</th><th>Comp</th><th>Requirement</th></tr>`;\n"
" x.rows.forEach(function(r,ri){var p=passOf(r.v,EN_ROWS[ri][2]);h+=`<tr><td class='rk'>${EN_ROWS[ri][0]}</td><td>${enNv(r.v[0])}</td><td>${enNv(r.v[1])}</td><td>${enNv(r.v[2])}</td><td><span class='enb ${p?'pass':'fail'}'>${p?'Pass':'Fail'}</span></td><td class='ph2'>${EN_ROWS[ri][1]}</td></tr>`;});\n"
" x.info.forEach(function(v,k){h+=`<tr><td class='rk'>${EN_INFO[k]}</td><td>${n(v,k<3?0:1)}</td><td>-</td><td>-</td><td><span class='enb info'>Info</span></td><td class='ph2'>Info Only</td></tr>`;});\n"
" return h+'</table>';}\n"
/* ITIC 차트 틀 — Report 탭 첫 표시 때 한 번만 그린다(1초 갱신은 표·차트 내용만 교체) */
"var ITIC_HDR=\"<div class='hsub'>ITIC (CBEMA) Curve</div><canvas id='it1' class='itcv'></canvas><div style='display:flex;gap:16px;margin-top:6px;font-size:11px;color:#8b9bb0'><span style='display:inline-flex;align-items:center;gap:5px'><i style='width:8px;height:8px;border-radius:50%;background:#f59e0b;display:inline-block'></i>Sag/Interruption</span><span style='display:inline-flex;align-items:center;gap:5px'><i style='width:8px;height:8px;border-radius:50%;background:#ef4444;display:inline-block'></i>Swell</span></div>\";\n"
"var ITIC_UP=[[0.0001,500],[0.001,200],[0.003,140],[0.003,120],[10,120],[10,110],[100,110]],ITIC_LO=[[0.0001,0],[0.02,0],[0.02,70],[0.5,70],[0.5,80],[10,80],[10,90],[100,90]];\n"
"function drawITIC(id,events){var cv=$(id);if(!cv)return;var w=cv.clientWidth||400;cv.width=w;cv.height=240;var g=cv.getContext('2d'),pl=40,pr=10,pt=12,pb=22,h=240;\n"
" var X=function(t){return pl+(Math.log(t)/Math.LN10+4)/6*(w-pl-pr);},Y=function(p){return h-pb-(p/500)*(h-pt-pb);};\n"
" g.clearRect(0,0,w,h);g.strokeStyle='rgba(128,140,155,.22)';g.fillStyle='#8b9bb0';g.font='8px sans-serif';\n"
" for(var e=-4;e<=2;e++){var x=X(Math.pow(10,e));g.beginPath();g.moveTo(x,pt);g.lineTo(x,h-pb);g.stroke();g.fillText('1e'+e,x-7,h-pb+9);}\n"
" for(var p=0;p<=500;p+=100){var y=Y(p);g.beginPath();g.moveTo(pl,y);g.lineTo(w-pr,y);g.stroke();g.fillText(p,2,y+3);}\n"
" function poly(pp,col){g.strokeStyle=col;g.lineWidth=2;g.beginPath();pp.forEach(function(q,i){var x=X(q[0]),y=Y(q[1]);if(i===0)g.moveTo(x,y);else g.lineTo(x,y);});g.stroke();}\n"
" poly(ITIC_UP,'#3b82f6');poly(ITIC_LO,'#ef4444');\n"
" (events||[]).forEach(function(ev){var ds=(ev.dur||0)/1000;if(ds<1e-4)ds=1e-4;if(ds>1e2)ds=1e2;var pc=ev.pct;if(pc==null||isNaN(pc))return;if(pc<0)pc=0;if(pc>500)pc=500;var col=(ev.type===2)?'#ef4444':'#f59e0b';g.beginPath();g.arc(X(ds),Y(pc),4,0,6.2832);g.fillStyle=col;g.fill();g.lineWidth=1;g.strokeStyle='#e8eef5';g.stroke();});}\n"
/* [26/11/20] SV900 Harmonics — Table: 16차씩 나눈 표를 가로로, Chart: 상별(L1/L2/L3) 막대 차트 각각 */
"function harmTables(x,ord,PL){var h=\"<div class='htw'>\",k,s;for(s=0;s<ord.length;s+=16){h+=\"<table class='ctbl hsm'><tr><th>Ord</th><th>\"+PL.join('</th><th>')+'</th></tr>';\n"
" for(k=s;k<Math.min(s+16,ord.length);k++)h+=`<tr><td class='rk'>${ord[k]}</td><td>${n(x.ph[0][k],2)}</td><td>${n(x.ph[1][k],2)}</td><td>${n(x.ph[2][k],2)}</td></tr>`;h+='</table>';}return h+'</div>';}\n"
"function nstep(x){if(!(x>0))return .1;var p=Math.pow(10,Math.floor(Math.log10(x))),m=x/p;return (m<=1?1:m<=2?2:m<=5?5:10)*p;}\n"
"function drawHarm1(id,v,ord,col){var cv=$(id);if(!cv)return;var w=cv.clientWidth||300,H=180;cv.width=w;cv.height=H;var g=cv.getContext('2d'),pl=34,pb=20,pt=8,nn=ord.length,mx=0.3,i;\n"
" for(i=0;i<nn;i++)if(v[i]>mx)mx=v[i];var st=nstep(mx/3),top=st*Math.ceil(mx/st),dp=st<0.1?2:st<1?1:0,ch=H-pt-pb,Y=function(q){return pt+ch-ch*q/top;};\n"
" g.clearRect(0,0,w,H);g.font='10px sans-serif';g.lineWidth=1;\n"
" for(var q=0;q<=top+st/2;q+=st){var y=Math.round(Y(q))+.5;g.strokeStyle='rgba(128,140,155,.25)';g.beginPath();g.moveTo(pl,y);g.lineTo(w,y);g.stroke();g.fillStyle='#8b9bb0';g.textAlign='right';g.fillText(q.toFixed(dp),pl-6,y+3);}\n"
" var gw=(w-pl-4)/nn,bw=Math.max(1,gw*0.55),ev=gw>=16?1:gw>=8?2:5;g.textAlign='center';\n"
" for(i=0;i<nn;i++){var x=pl+i*gw,b=Math.max(0,v[i]||0),bh=ch*Math.min(b,top)/top;g.fillStyle=col;g.fillRect(x+(gw-bw)/2,pt+ch-bh,bw,bh);\n"
"  if(ord[i]%ev===0||ev===1){g.fillStyle='#8b9bb0';g.fillText(ord[i],x+gw/2,H-5);}}g.textAlign='left';}\n"
"function syncHv(){var a=$('hvt'),b=$('hvc');if(a)a.className='btn'+(harmView==='table'?' primary':'');if(b)b.className='btn'+(harmView==='chart'?' primary':'');}\n"
/* [26/11/19] Alarm/Event/ITIC 이력 — /api/evlog 로 링버퍼(채널당 1024건)를 최신순 직접 조회.
   Top/Up/Down/Bottom(Modbus 페이지 창 이동) 대신: 1초마다 최신 50건을 받아 목록 위에 합치고,
   표 끝까지 스크롤하면 다음 50건을 이어받는다. 표 틀은 탭 진입 때 한 번만 만들어 스크롤 위치를 유지.
   kind 0=알람, 1=이벤트, 2=ITIC(CH1) */
"var EVS={};\n"
"function evSt(k,ch){var id=k+'_'+ch;return EVS[id]||(EVS[id]={rows:[],total:0,busy:0});}\n"
"function evKey(r){return JSON.stringify(r);}\n"
/* 최신 페이지(pg)를 기존 목록 앞에 합친다: 기존 첫 행이 pg 안 d번째에 있으면 새로 d건이 들어온 것 */
"function evMerge(s,pg,tot){var o=s.rows,d=-1,i,k0;if(o.length>pg.length){k0=evKey(o[0]);for(i=0;i<pg.length;i++)if(evKey(pg[i])===k0){d=i;break;}}s.rows=d<0?pg:pg.concat(o.slice(pg.length-d));if(s.rows.length>tot)s.rows.length=tot;s.total=tot;}\n"
"function evPh(m){var p=[];if(m&1)p.push('L1');if(m&2)p.push('L2');if(m&4)p.push('L3');return p.join(',')||'-';}\n"
"function evRow(k,e){if(k===0)return `<tr><td class='rk'>${esc(acn(e.chan))}</td><td><span class='st ${e.set?'set':'clr'}'>${e.set?'Set':'Clear'}</span></td><td>${n(e.value,2)}</td><td class='ts'>${ts2(e.ts)}</td></tr>`;\n"
" var t=ET[e.type]||['#'+e.type,'oc'];return `<tr><td><span class='evt ${t[1]}'>${t[0]}</span></td><td class='ts'>${ts2(e.ts)}</td><td>${e.dur}</td><td>${evPh(e.mask)}</td><td>${n(e.level,2)}</td></tr>`;}\n"
"function evHead(k){return k===0?'<tr><th>Channel</th><th>State</th><th>Value</th><th>Time</th></tr>':'<tr><th>Type</th><th>Start Time</th><th>Dur(ms)</th><th>Phase</th><th>Level</th></tr>';}\n"
"function evBox(k,ch,btn){return `<div class='evmeta'><span class='ph2' id='evc${k}_${ch}'></span>${btn}</div><div class='evbox' onscroll='evScr(this,${k},${ch})'><table class='ctbl'><thead>${evHead(k)}</thead><tbody id='evt${k}_${ch}'></tbody></table></div>`;}\n"
"function evBtn(ch,af,cf){return IS_ADMIN?`<span class='evbtn'><button class='btn' onclick='${af}(${ch})'>Ack</button><button class='btn warn' onclick='${cf}(${ch})'>Clear</button></span>`:'';}\n"
"function evPaint(k,ch){var s=evSt(k,ch),b=$('evt'+k+'_'+ch),c=$('evc'+k+'_'+ch);if(!b)return;\n"
" b.innerHTML=s.rows.length?s.rows.map(function(e){return evRow(k,e);}).join(''):`<tr><td colspan='${k===0?4:5}' class='empty'>${k===0?'No alarm log':'No events'}</td></tr>`;\n"
" if(c)c.textContent=s.total?(s.rows.length+' / '+s.total):'';if(k===2)drawITIC('it1',s.rows);}\n"
"function evScr(el,k,ch){if(el.scrollTop+el.clientHeight>=el.scrollHeight-40)evMore(k,ch);}\n"
/* 다음 페이지: 마지막 행 1건을 겹쳐 받아, 그 사이 새 이력이 들어와 밀린 만큼 중복을 잘라낸다 */
"function evMore(k,ch){var s=evSt(k,ch);if(s.busy||s.rows.length>=s.total)return;s.busy=1;var off=s.rows.length?s.rows.length-1:0;\n"
" j('/api/evlog?kind='+k+'&ch='+ch+'&off='+off+'&num=51').then(function(r){s.busy=0;var x=r.d&&r.d.ok&&r.d.ch[0];if(!x)return;\n"
"  var a=x.rows,i,l=s.rows.length?evKey(s.rows[s.rows.length-1]):null;if(l)for(i=0;i<a.length;i++)if(evKey(a[i])===l){a=a.slice(i+1);break;}\n"
"  s.rows=s.rows.concat(a);if(s.rows.length>x.total)s.rows.length=x.total;s.total=x.total;evPaint(k,ch);}).catch(function(){s.busy=0;});}\n"
"function alStat(x){var t=$('ast'+x.n),c=$('asn'+x.n);if(!t)return;var h='<tr><th>Alarm Channel</th><th>State</th><th>Count</th></tr>';\n"
" if(!x.status.length)h+=\"<tr><td colspan='3' class='empty'>No active alarms</td></tr>\";x.status.forEach(function(s){h+=`<tr><td class='rk'>${esc(acn(s.chan))}</td><td><span class='st set'>Set</span></td><td>${s.count}</td></tr>`;});\n"
" t.innerHTML=h;if(c)c.textContent='('+x.status.length+' active)';}\n"
"function wrCmd(a,v){if(!IS_ADMIN){alert('Admin only');return;}jp('/api/setreg',{addr:a,type:'u16',val:v}).then(function(){setTimeout(pollLoop,300);});}\n"
"function clrAlarm(n){if(confirm('Clear Alarm CH'+n+'?'))wrCmd(7828+n,4660);}\n"
"function clrEvent(n){if(confirm('Clear Event CH'+n+'?'))wrCmd(7832+n,4660);}\n"
"function clrBtn(fn,n){return IS_ADMIN?\"<div class='pgctl'><button class='btn warn' onclick='\"+fn+\"(\"+n+\")'>Clear</button></div>\":'';}\n"
"function clrMinmax(n){if(confirm('Clear Min/Max CH'+n+'?'))wrCmd(7820+n,4660);}\n"
"function clrEnergy(n){if(confirm('Clear Energy CH'+n+'?'))wrCmd(7824+n,4660);}\n"
"function clrDemand(n){if(confirm('Clear Demand CH'+n+'?'))wrCmd(7816+n,4660);}\n"
"function ackAlarm(n){wrCmd(7844+n,4660);}\n"
"function ackEvent(n){wrCmd(7848+n,4660);}\n"
"function clearPI(){if(confirm('Clear PI?'))wrCmd(7815,4660);}\n"
"var egyEd=0,egyD=null;\n"
"function egyRender(){if(!egyD)return;var b=IS_ADMIN?(egyEd?\"<div class='pgctl'><button class='btn primary' onclick='egyWr()'>Write</button><button class='btn' onclick='egyEd=0;egyRender()'>Cancel</button></div>\":\"<div class='pgctl'><button class='btn' onclick='egyEd=1;egyRender()'>Edit</button></div>\"):'';$('chbody').innerHTML=chCards(egyD.now,function(x){var lg=egyD.log.filter(function(e){return e.n===x.n;})[0];return b+(egyEd?'':clrBtn('clrEnergy',x.n))+bEgyNow(x,egyEd)+(lg?bEgyLog(lg):'');});}\n"
"function egyWr(){var els=document.querySelectorAll('#chbody .ein'),c=[],i=0,chs={};els.forEach(function(e){if(e.value!==e.getAttribute('data-o'))c.push(e);});if(!c.length){egyEd=0;egyRender();return;}(function w(){if(i>=c.length){Object.keys(chs).forEach(function(ch){wrCmd(7824+parseInt(ch),0x5678);});if(confirm('Save energy edit to FLASH now? (OK=persist via Save Set / Cancel=RAM only, revert on reboot)'))setTimeout(function(){wrCmd(7799,0x1234);},1200);egyEd=0;setTimeout(pollLoop,400);return;}var e=c[i++],v=Math.round(parseFloat(e.value)*10);if(!isFinite(v)||v<0)v=0;var a=+e.getAttribute('data-a');chs[Math.floor(a/10000)+1]=1;jp('/api/setreg',{addr:a,type:'u32',val:v}).then(w).catch(w);})();}\n"
"function loadChannelTab(){var t=chTabCur;\n"
/* [26/11/20] 고조파·파형은 5초 주기(SV900 동일) — 파형 캡처(copyModbusWaveData)·큰 JSON 을 매초 만들지 않아 장비 부하·Modbus 경합 감소. 탭/옵션 변경 시 pqT=0 으로 즉시 */
" if(t==='harmonics'||t==='waveform'){if(Date.now()-pqT<5000)return Promise.resolve();pqT=Date.now();}\n"
" if(t==='meter'||t==='phase'){var fn=(t==='meter'?bMeter:bPhase);return j('/api/channels').then(function(r){if(chTabCur!==t)return;if(!r.d.ok){chErr(fn);return;}chStat(true);lastCh=r.d.ch;$('chbody').innerHTML=chCards(r.d.ch,fn);}).catch(function(){if(chTabCur===t)chErr(fn);});}\n"
" if(t==='minmax')return j('/api/minmax').then(function(r){if(chTabCur!==t)return;if(!r.d.ok){chErr(bMm);return;}chStat(true);lastCh=r.d.ch;$('chbody').innerHTML=chCards(r.d.ch,bMm);}).catch(function(){if(chTabCur==='minmax')chErr(bMm);});\n"
" if(t==='energy'){if(egyEd)return Promise.resolve();return j('/api/energynow').then(function(r){if(chTabCur!==t||egyEd)return null;if(!r.d.ok){chStat(false);return null;}return j('/api/energylog').then(function(r2){return{now:r.d.ch,log:(r2.d&&r2.d.ok)?r2.d.ch:[]};});}).then(function(d){if(!d||chTabCur!=='energy'||egyEd)return;egyD=d;chStat(true);egyRender();}).catch(chFail);}\n"
" if(t==='demand')return j('/api/demandlog').then(function(r){if(chTabCur!==t)return;if(!r.d.ok){chStat(false);return;}chStat(true);\n"
"  $('chbody').innerHTML=chCards(r.d.ch,function(x){var pm=x.peaki*15,ph=Math.floor(pm/60),pmm=pm%60;return clrBtn('clrDemand',x.n)+`<div class='cmeta'>peak ${n(x.peak,2)} kW @ ${p2(ph)}:${p2(pmm)} · avg ${n(x.avg,2)} kW · ${ts2(x.ts)}</div><canvas id='dm${x.n}' class='dmcv'></canvas>`;});\n"
"  r.d.ch.forEach(function(x){drawDemand('dm'+x.n,x.vals,x.peak);});\n"
" }).catch(chFail);\n"
" if(t==='harmonics')return j('/api/harmonics?opt='+harmOpt).then(function(r){if(chTabCur!==t)return;if(!r.d.ok){chStat(false);return;}chStat(true);\n"
"  var ord=r.d.orders,PL=harmOpt==='lv'?['L12','L23','L31']:['L1','L2','L3'];\n"
"  var body=function(x){if(harmView==='table')return harmTables(x,ord,PL);var s='';for(var p=0;p<3;p++)s+=\"<div class='hph'>\"+PL[p]+\" <small>(%)</small></div><canvas id='hc\"+x.n+'_'+p+\"' class='hcv'></canvas>\";return s;};\n"
"  var draw=function(x){if(harmView==='chart')for(var p=0;p<3;p++)drawHarm1('hc'+x.n+'_'+p,x.ph[p],ord,PCOL[p]);};\n"
"  if(harmOpt==='cur'){$('chbody').innerHTML=chCards(r.d.ch,body);r.d.ch.forEach(draw);return;}\n"
"  var x=r.d.ch.filter(function(c){return c.n===1;})[0];\n"
"  if(!x){$('chbody').innerHTML=\"<p class='stub'>no data</p>\";return;}\n"
"  $('chbody').innerHTML=\"<div class='chcard'><div class='chh'>Voltage (common, CH1~3)</div>\"+body(x)+\"</div>\";draw(x);\n"
" }).catch(chFail);\n"
/* [26/11/20] SV900 Waveform: 선택 채널(CH 탭) 1개의 Voltage·Current — /api/waveform?ch=N 로 그 채널만 받음 */
" if(t==='waveform'){if(wvCh>NCH)wvCh=1;return j('/api/waveform?ch='+wvCh).then(function(r){if(chTabCur!==t)return;if(!r.d.ok){chStat(false);return;}chStat(true);var x=r.d.channels[0];\n"
"  if(!x){$('chbody').innerHTML=wvTabs()+\"<p class='stub'>no data</p>\";return;}\n"
"  $('chbody').innerHTML=wvTabs()+\"<div class='chcard'><div class='hph'>Voltage <small>(V)</small></div>\"+WLG+\"<canvas id='wvV' class='wcv'></canvas><div class='hph'>Current <small>(A)</small></div>\"+WLG+\"<canvas id='wvI' class='wcv'></canvas></div>\";\n"
"  drawLines('wvV',x.v);drawLines('wvI',x.i);}).catch(chFail);}\n"
/* [26/11/20] Report 주 선택(SV900 EN50160 Report 처럼): This Week = rpt[0], Last Week = rpt[1](Modbus 930~). 장비에 있는 두 주만 */
" if(t==='report')return Promise.all([j('/api/en50160?wk='+rptWk),j('/api/evlog?kind=2&off=0&num=50')]).then(function(a){if(chTabCur!==t)return;var r=a[0],q=a[1];if(!r.d.ok){chStat(false);return;}chStat(true);var x=r.d.ch[0];if(!x)return;\n"
"  if(!$('rp1')){var s=evSt(2,1);s.rows=[];s.total=0;$('chbody').innerHTML=\"<div class='chcard'><div class='chh'>CH1 · EN50160 <span class='hvsw rwk'><button class='btn' id='rw0' onclick='rptSel(0)'>This Week</button><button class='btn' id='rw1' onclick='rptSel(1)'>Last Week</button></span></div><div id='rp1'></div>\"+ITIC_HDR+\"<div class='hsub'>ITIC List (Voltage)</div>\"+evBox(2,1,'')+'</div>';}\n"
"  rwkSync();$('rp1').innerHTML=x.start?bReport(x):\"<p class='stub'>No report for this week (file not found).</p>\";var y=q.d&&q.d.ok&&q.d.ch[0];if(y)evMerge(evSt(2,1),y.rows,y.total);evPaint(2,1);}).catch(chFail);\n"
" if(t==='alarm'||t==='event'){var k=(t==='alarm')?0:1;return j('/api/evlog?kind='+k+'&off=0&num=50').then(function(r){if(chTabCur!==t)return;if(!r.d.ok){chStat(false);return;}chStat(true);\n"
"  if(!$('evt'+k+'_1')){CHN.forEach(function(x){var s=evSt(k,x.n);s.rows=[];s.total=0;});\n"
"   $('chbody').innerHTML=chCards(CHN,function(x){return k===0?`<div class='hsub'>Alarm Status <span class='ph2' id='asn${x.n}'></span></div><table class='ctbl' id='ast${x.n}'></table><div class='hsub'>Alarm Log</div>`+evBox(0,x.n,evBtn(x.n,'ackAlarm','clrAlarm')):evBox(1,x.n,evBtn(x.n,'ackEvent','clrEvent'));});}\n"
"  r.d.ch.forEach(function(x){evMerge(evSt(k,x.n),x.rows,x.total);evPaint(k,x.n);if(k===0)alStat(x);});}).catch(chFail);}\n"
" return Promise.resolve();}\n"
"function runCmd(ci){var c=CMDS[ci],id='c'+ci;\n"
" if(c.utc){var v=$('u_'+id).value;if(!v){alert('Enter time');return;}var m=v.trim().split(/[-T: ]+/);if(m.length<5||m.some(function(x){return x===''||isNaN(+x);})){alert('Format: YYYY-MM-DD HH:MM:SS (24h)');return;}var ep=Math.floor(Date.UTC(+m[0],+m[1]-1,+m[2],+m[3],+m[4],+m[5]||0)/1000)-TZ*60;if(!confirm('Set Time to '+v.replace('T',' ')+' ?'))return;jp('/api/setreg',{addr:c.addr,type:'u32',val:ep}).then(function(r){cmdDone(r,c);});return;}\n"
" var addr=c.addr+(c.tgt?(+$('t_'+id).value):0),msg=c.l+' run?';if(c.danger)msg=c.l+' - '+(c.danger==2?'Factory reset':(c.note==='reboot'?'Device will reboot':'Irreversible'))+'. Continue?';\n"
" if(!confirm(msg))return;if(c.danger==2&&!confirm('Really reset?'))return;\n"
" jp('/api/setreg',{addr:addr,type:'u16',val:4660}).then(function(r){cmdDone(r,c);});}\n"
/* setup: Channel Setting - Alarm Settings 32행 */
"function u16toF(lo,hi){var b=new ArrayBuffer(4),d=new DataView(b);d.setUint16(0,lo,true);d.setUint16(2,hi,true);return d.getFloat32(0,true);}\n"
"function fToU16(f){var b=new ArrayBuffer(4),d=new DataView(b);d.setFloat32(0,f,true);return [d.getUint16(0,true),d.getUint16(2,true)];}\n"
"function fnum(x){return String(Math.round(x*100)/100);}\n"
"var alCh=1,COND_OPT=\"<option value='0'>&lt;</option><option value='1'>&gt;</option>\",ACT_OPT=\"<option value='0'>None</option><option value='1'>Relay</option><option value='2'>Beep</option>\";\n"
"function alSel(c){alCh=c;loadAlarm();}\n"
"function alSelCell(addr,val,opts,cls){return \"<select class='\"+cls+\"' data-addr='\"+addr+\"' data-type='u16' data-orig='\"+val+\"' data-val='\"+val+\"' \"+(IS_ADMIN?'':'disabled')+\" onchange='setMark(this)'>\"+opts+'</select>';}\n"
"function alNum(addr,val){return \"<input type='number' data-addr='\"+addr+\"' data-type='u16' data-orig='\"+val+\"' value='\"+val+\"' \"+(IS_ADMIN?'':'disabled')+\" oninput='setMark(this)'>\";}\n"
"function alFloat(addr,val){var s=fnum(val);return \"<input type='number' step='0.1' data-addr='\"+addr+\"' data-type='float' data-orig='\"+s+\"' value='\"+s+\"' \"+(IS_ADMIN?'':'disabled')+\" oninput='setMark(this)'>\";}\n"
/* 6854(compare Time Delay, 종전 Alarm Def 탭)부터 함께 읽는다: w[0]=6854, 알람 32행은 w[4]~ (6858~) */
"function loadAlarm(){var ab=(alCh-1)*10000,base=ab+6858;\n"
" return j('/api/regs?addr='+(ab+6854)+'&n=196').then(function(r){if(!r.d.ok){$('setBody').innerHTML=\"<p class='stub'>load error</p>\";return;}var w0=r.d.words,w=w0.slice(4);\n"
"  var h=\"<div style='margin-bottom:12px'>\";for(var c=1;c<=NCH;c++)h+=\"<button class='btn\"+(c===alCh?' primary':'')+\"' style='margin-right:6px' onclick='alSel(\"+c+\")'>CH\"+c+'</button>';h+='</div>';\n"
"  h+=\"<div class='srow' style='max-width:420px;margin-bottom:10px'><span class='sk'>Compare Time Delay (s)</span>\"+alNum(ab+6854,w0[0])+'</div>';\n"
"  var acOpt='';for(var i=0;i<AC.length;i++)acOpt+=\"<option value='\"+i+\"'>\"+esc(AC[i])+'</option>';\n"
"  h+=\"<div style='overflow-x:auto'><table class='atbl'><tr><th>#</th><th>Channel</th><th>Cond</th><th>Hyst(%)</th><th>Action</th><th>Level</th></tr>\";\n"
"  for(var n=0;n<32;n++){var b=base+6*n,o=6*n,chan=w[o],en=chan>0;\n"
"   h+=\"<tr class='\"+(en?'aon':'aoff')+\"'><td>\"+(n+1)+'</td><td>'+alSelCell(b,chan,acOpt,'awide')+'</td><td>'+alSelCell(b+1,w[o+1],COND_OPT,'')+'</td><td>'+alNum(b+2,w[o+2])+'</td><td>'+alSelCell(b+3,w[o+3],ACT_OPT,'')+'</td><td>'+alFloat(b+4,u16toF(w[o+4],w[o+5]))+'</td></tr>';}\n"
"  h+='</table></div>';$('setBody').innerHTML=h;\n"
"  document.querySelectorAll('#setBody select[data-val]').forEach(function(s){s.value=s.getAttribute('data-val');});\n"
"  sn('Channel>0=on. Save & Apply.');});}\n"
/* boot */
"var _busy=false,_tick=0,_busyT=0;\n"
"function pollFin(){_busy=false;_tick++;}\n"
"function pollLoop(){if(_busy){if(Date.now()-_busyT>8000){_busy=false;}else{return;}}if(window.__pollOn===false)return;_busyT=Date.now();\n"
" if(cur==='dash'){_busy=true;loadDash().then(function(){if(_tick%3===0)return loadEvents();}).catch(function(){}).then(pollFin);}\n"
" else if(cur==='feeder'){_busy=true;loadFeeder().catch(function(){}).then(pollFin);}\n"
" else if(cur==='channel'){_busy=true;loadChannelTab().catch(function(){}).then(pollFin);}\n"
" else if(cur==='io'){_busy=true;loadIom().catch(function(){}).then(pollFin);}\n"
" else if(cur==='maint'){_busy=true;Promise.all([sysStat().catch(function(){}),(!DEVB||Date.now()-DEVB.at>10000)?devNow():0]).then(pollFin);}\n"
"}\n"
"tbtn();clk();setInterval(clk,1000);setInterval(pollLoop,1000);me();\n"
"</script></body></html>\n";
#endif

#include "web_index_gz.h"	/* INDEX_HTML_GZ[] — tools/gen_web_gz.ps1 자동 생성 */

/* 임베디드 SPA 서빙(고정 길이, gzip — 현용 브라우저는 모두 gzip 지원) */
static error_t serveIndex(HttpConnection *c)
{
	error_t e;
	httpInitResponseHeader(c);
	c->response.contentType   = "text/html";
	c->response.contentLength = sizeof(INDEX_HTML_GZ);
	c->response.gzipEncoding  = TRUE;	/* Content-Encoding: gzip */
	c->response.keepAlive     = FALSE;
	/* SPA는 펌웨어에 내장 — 캐시 지시자가 없으면 브라우저가 예전 페이지를 계속 써서
	 * 펌웨어를 갱신해도 새 화면/로직이 반영되지 않는다(Chrome 휴리스틱 캐시). */
	c->response.noCache       = TRUE;
	e = httpWriteHeader(c);
	if (e) return e;
	e = httpWriteStream(c, INDEX_HTML_GZ, sizeof(INDEX_HTML_GZ));
	if (e) return e;
	return httpCloseStream(c);
}

/*----------------------------------------------------------------------------
 * 요청 라우터 — 항상 직접 응답(미처리 경로 404). ERROR_NOT_FOUND(=정적파일 S0: 폴백)는 쓰지 않는다
 *  CycloneTCP(http_server_misc.c)는 "/"를 defaultDocument("index.html", 슬래시 없음)로
 *  치환해 콜백에 넘긴다 → 루트는 "index.html"(슬래시 없음)로도 매칭.
 *  로그인 필요 API는 세션 없으면 401.
 *----------------------------------------------------------------------------*/
static error_t webRequestCallback(HttpConnection *c, const char_t *uri)
{
	if (!strcmp(uri, "/") ||
	    !strcmp(uri, "index.html") || !strcmp(uri, "/index.html") ||
	    !strcmp(uri, "index.htm")  || !strcmp(uri, "/index.htm"))
		return serveIndex(c);

	/* 인증(무개방) */
	if (!strcmp(uri, "/api/login"))  return apiLogin(c);
	if (!strcmp(uri, "/api/logout")) return apiLogout(c);
	if (!strcmp(uri, "/api/me"))     return apiMe(c);

	/* 원격 대시보드 서명링크(무개방 — 서명·nonce로 인증). 기본 꺼짐: comm.remoteEn(7420)=0이면
	 * 처리하지 않고 맨 아래 404(기능이 없는 장비와 동일하게 보임). 저장 즉시 반영 */
	if (pdb->comm.remoteEn == 1) {		/* 저장 경로엔 정규화가 없어 1만 ON으로 본다 */
		if (!strcmp(uri, "/auth/remoteNonce"))     return apiRemoteNonce(c);
		if (!strncmp(uri, "/dashboard/", 11))      return apiRemoteDashboard(c, uri);
	}

	/* 쓰기(admin) */
	if (!strcmp(uri, "/api/sv300/command")) return apiCommand(c);
	if (!strcmp(uri, "/api/setreg"))        return apiSetReg(c);
	if (!strcmp(uri, "/api/savecfg"))       return apiSaveCfg(c);
	if (!strcmp(uri, "/api/snmp") && !strcmp(c->request.method, "POST")) return apiSnmpSet(c);
	if (!strcmp(uri, "/api/fwupload"))      return apiFwUpload(c);
	if (!strcmp(uri, "/api/fwstatus"))      return apiFwStatus(c);
	if (!strcmp(uri, "/api/fwapply"))       return apiFwApply(c);
	if (!strcmp(uri, "/api/logo") && !strcmp(c->request.method, "POST")) return apiLogoUpload(c);
	if (!strcmp(uri, "/api/logoreset"))     return apiLogoReset(c);

	/* 조회(로그인 필요) */
	if (!strncmp(uri, "/api/", 5)) {
		if (webRole(c) == ROLE_NONE)
			return webJsonStatus(c, 401, "{\"ok\":false,\"error\":\"auth\"}");
		if (!strcmp(uri, "/api/dashboard"))    return apiDashboard(c);
		if (!strcmp(uri, "/api/sv300/events")) return apiEvents(c);
		if (!strcmp(uri, "/api/evlog"))        return apiEvLog(c);
		if (!strcmp(uri, "/api/feeders"))      return apiFeeders(c);
		if (!strcmp(uri, "/api/channels"))     return apiChannels(c);
		if (!strcmp(uri, "/api/minmax"))       return apiMinmax(c);
		if (!strcmp(uri, "/api/energynow"))    return apiEnergyNow(c);
		if (!strcmp(uri, "/api/energylog"))    return apiEnergyLog(c);
		if (!strcmp(uri, "/api/energy.csv"))   return apiEnergyCsv(c);
		if (!strcmp(uri, "/api/demandlog"))    return apiDemandLog(c);
		if (!strcmp(uri, "/api/demand.csv"))   return apiDemandCsv(c);
		if (!strcmp(uri, "/api/harmonics"))    return apiHarmonics(c);
		if (!strcmp(uri, "/api/waveform"))     return apiWaveform(c);
		if (!strcmp(uri, "/api/en50160"))      return apiEn50160(c);
		if (!strcmp(uri, "/api/general"))      return apiGeneral(c);
		if (!strcmp(uri, "/api/snmp"))         return apiSnmpGet(c);
		if (!strcmp(uri, "/api/remotelog"))    return apiRemoteLog(c);
		if (!strcmp(uri, "/api/logoinfo"))     return apiLogoInfo(c);
		if (!strcmp(uri, "/api/fsinfo"))       return apiFsInfo(c);
		if (!strcmp(uri, "/api/logo"))         return apiLogoGet(c);
		if (!strncmp(uri, "/api/regs", 9))     return apiRegs(c);
		return webJsonStatus(c, 404, "{\"ok\":false,\"error\":\"notfound\"}");
	}

	/* [26/11/19] 정적파일(S0:) 폴백 차단 — ERROR_NOT_FOUND 를 돌려주면 CycloneTCP 가 rootDirectory("/")
	 * 기준으로 NOR 파일을 인증 없이 그대로 보낸다(/system/websec.d·usrApp.bin·설정 파일 등).
	 * 내장 웹·confWebApp 모두 정적파일을 쓰지 않음(confWebApp 은 FTP) → 모든 미처리 경로는 404 */
	return webJsonStatus(c, 404, "{\"ok\":false,\"error\":\"notfound\"}");
}

/*----------------------------------------------------------------------------
 * 장치 호스트명 — sv300-<SN 하위4바이트>
 *  mDNS·인터페이스 호스트명(LLMNR/DHCP)·SNMP sysName 공용
 *----------------------------------------------------------------------------*/
void webGetHostname(char *buf, size_t size)
{
	/* SN(Serial Number, pcal->sn) 하위 4바이트 기반 호스트명 (3바이트는 타제품과 중복 우려).
	 * sn[1] 바이트는 hex 가 아니라 10진수 의미값이다 (년/월/일/일련번호) —
	 * FS.c cmd_macset 이 10진수로 입력받아 그대로 바이트에 넣는다.
	 * 예) 25년 1월 2일 3번 -> "sv300-250102003". 일련번호는 0~255 라 3자리.
	 * 부트로더(SV300_boot/boot.c)와 반드시 같은 포맷을 유지할 것. */
	snprintf(buf, size, "sv300-%02u%02u%02u%03u",
	         (unsigned)((pcal->sn[1] >> 24) & 0xff), (unsigned)((pcal->sn[1] >> 16) & 0xff),
	         (unsigned)((pcal->sn[1] >>  8) & 0xff), (unsigned)( pcal->sn[1]        & 0xff));
}

/* SNMP sysDescr — 시리얼 콘솔 배너와 동일한 FW 표기 */
void webGetSysDescr(char *buf, size_t size)
{
	METER_INFO *inf = &meter[0].info;

	snprintf(buf, size, "SV300 FW V%02X.%02X (%02u/%02u/%02u)",
	         (inf->fwVer >> 8) & 0xff, inf->fwVer & 0xff,
	         (unsigned)inf->fwBuildYear, (unsigned)inf->fwBuildMon, (unsigned)inf->fwBuildDay);
}

/*----------------------------------------------------------------------------
 * mDNS responder — http://sv300-<SN 하위4바이트>.local/
 *----------------------------------------------------------------------------*/
void webMdnsStart(NetInterface *interface)
{
	MdnsResponderSettings s;
	char host[24];
	error_t e;

	mdnsResponderGetDefaultSettings(&s);
	s.interface = interface;
	e = mdnsResponderInit(&webMdns, &s);
	if (e) { printf("[WEB] mDNS init failed (%d)\n", (int)e); return; }

	webGetHostname(host, sizeof(host));
	mdnsResponderSetHostname(&webMdns, host);

	e = mdnsResponderStart(&webMdns);
	if (e) { printf("[WEB] mDNS start failed (%d)\n", (int)e); return; }
	printf("[WEB] mDNS: http://%s.local/\n", host);
}

/*----------------------------------------------------------------------------
 * 서버 기동 — 계측 우선 위해 LOW 우선순위.
 *----------------------------------------------------------------------------*/
void webServerStart(NetInterface *interface)
{
	HttpServerSettings s;
	error_t e;
	uint_t i;

	webRandSeed(interface);
	webKeyLoad();
	rnInit(interface);

	httpServerGetDefaultSettings(&s);
	s.interface      = interface;
	s.port           = 80;
	s.maxConnections = HTTP_SERVER_MAX_CONNECTIONS;
	s.connections    = webConns;
	strcpy(s.rootDirectory, "/");
	strcpy(s.defaultDocument, "index.html");
	s.requestCallback = webRequestCallback;

	s.listenerTask.priority = OS_TASK_PRIORITY_LOW;
	for (i = 0; i < HTTP_SERVER_MAX_CONNECTIONS; i++)
		s.connectionTask[i].priority = OS_TASK_PRIORITY_LOW;

	e = httpServerInit(&webCtx, &s);
	if (e) { printf("[WEB] init failed (%d)\n", (int)e); return; }
	e = httpServerStart(&webCtx);
	if (e) { printf("[WEB] start failed (%d)\n", (int)e); return; }
	printf("[WEB] HTTP on :80 (login: ntek/0300, sv300/0000)\n");
	/* mDNS는 여기서 띄우지 않는다 — main.c 네트워크 기동부에서 별도 호출(webMdnsStart). */
}
