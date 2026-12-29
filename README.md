# SV300 펌웨어 — 빌드 · 설정 · 교정 가이드 & 문서 인덱스

LPC4330(Cortex-M4) + ADE9000 ×3(M0~M2) 기반 3채널(9피더) 전력품질 계측기.
CycloneTCP(웹·Modbus TCP·FTP·mDNS·SNMP·MQTT) + RTX, 내장웹(web.c) + 외부 설정툴 confWebApp.

> **main 브랜치 기준**(26/11/10 web 통합, 메모리맵 `_261120`: 통신 설정 7110~7519, 명령 7788~, 장치 시계 UTC). 2026-11-23 갱신.
> 2026-10-16~19 교정 수정(§7.5·§7.6) 중 `uGainSel`·1P2W 전력량은 `91ed84c`(11/06)로 반영, `setGainW` V·I/VA 방식도 반영(11/06). **CT_100mA PGA 2x 는 채택하지 않음**(현재 1x).

---

## 1. 문서 인덱스

### 1.1 작업 기록
| 문서 | 내용 |
|---|---|
| [WORKLOG.md](WORKLOG.md) | 날짜별 작업 요약 (최신이 위) |
| [TODO.md](TODO.md) | 미해결 / 별건 / 실기 검증 대기 작업 |
| [FWUPDATE](FWUPDATE) | 파일·함수 단위 상세 변경 이력 (커밋마다 갱신) |
| [src/README.TXT](src/README.TXT) | 2026-02 ~ 10-07 버전별 이력 원본 — **보존용, 더 이상 갱신 안 함** |

### 1.2 설계 · 참조 문서
| 문서 | 내용 |
|---|---|
| [WEBSERVER_PORTING.md](WEBSERVER_PORTING.md) | 내장웹(web.c) ↔ confWebApp 역할 분담·제한 원칙·지원 현황 |
| [document/SV300_쓰레드구조_분석.md](document/SV300_쓰레드구조_분석.md) | RTOS 태스크 구조·우선순위 |
| [document/ADE9000_멀티쓰레딩_구조.md](document/ADE9000_멀티쓰레딩_구조.md) · [ADE9000_단일스레드_전환설계.md](document/ADE9000_단일스레드_전환설계.md) · [ADE9000_리팩토링_작업로그.md](document/ADE9000_리팩토링_작업로그.md) | ADE9000 버스/스레드 설계 |
| `memorymap/` | Modbus 메모리맵 엑셀 — **파일명 날짜가 최신인 것이 기준** (코드 주석의 옛 파일명은 무시). `ext_<파일명>` = ToDo&Log 시트를 뺀 외부 배포용 사본(26/11/23~, 맵 수정 시 함께 생성) |
| [snmp.md](snmp.md) | **SNMP 프로토콜 개발자료** — 설계·MIB·PEN·시험방법(TC-01~12)·TODO §8 |
| [mqtt_app.c](src/mqtt_app.c) | MQTT 퍼블리셔 — GEMS35x JSON 배열 페이로드(공통 + `fN_*` 피더), 설정은 §9 |
| [document/SV300_웹서버_사용자매뉴얼_v0.2.docx](document/) | 납품용 사용자 매뉴얼(간결판) — 첫 접속(자동 IP)·표시등·IP 설정·모니터링 (v0.2: 26/11/20 화면 개편 반영) |
| [document/WEBSERVER_종합비교표.pdf](document/) | 내장웹 ↔ confWebApp 지원 현황 표(WEBSERVER_PORTING.md 종합 비교표 출력본) |

---

## 2. 빌드

### 2.1 툴체인
- **Keil µVision4 `C:\Keil_v473`** 로 빌드한다. Keil_v5 / v5_29 는 헤더 누락·fat 링크 충돌로 실패
- **SV300·SV400 을 동시에 빌드하지 않는다** — 26/12/29 동시 빌드 바이너리가 부팅 중 홀딩(단독 빌드는 정상). 하나씩 순서대로
- 부트로더는 별도 프로젝트 `D:\PROJECT\SV300_boot`

### 2.2 프로젝트 · 타깃
| 프로젝트 | 용도 | Target | Define (공통부 생략*) |
|---|---|---|---|
| `keil/SV300.uvproj` | **디버깅**(Keil Download) | `SV300` | `METER_TEST_DATA` |
| | | `SV300_3CH` | `METER_TEST_DATA NOSDMEM HWV1 CH3` |
| | | **`SV300_3CH_16M`** ← 개발 | `NOSDMEM HWV1 CH3 HWV2 DTEST` |
| `keil/SV300_app.uvproj` | **필드 펌웨어**(부트로더 + app) | `SV300_app` | `METER_TEST_DATA _WDT_EN` |
| | | `SV300_3CH_app` | `NOSDMEM HWV1 CH3` |
| | | **`SV300_3CH_app_16M`** ← 시험/출하 | `NOSDMEM HWV1 CH3 _WDT_EN HWV2` |

\* 공통: `LPC4330 USE_LPCXPRESSO_4337 CMSIS_BITPOSITIONS GPL_LICENSE_TERMS_ACCEPTED CORE_M4 USE_KSZ8863 GEMS9000 EXT_RTC _FTP_SERVER VFRMS`

| Define | 의미 |
|---|---|
| `NOSDMEM` | SD 메모리 없음 |
| `HWV1` / `CH3` | 3채널 HW(미터 칩 셀렉트 3개) |
| `HWV2` | SPI NOR flash 16MB |
| `DTEST` | 디버그 시험용 (공장초기화 기본 IP 끝자리 125) |
| `_WDT_EN` | 워치독 활성 |
| `METER_TEST_DATA` | 시험 데이터 (구형 타깃) |

- 흐름: **SV300_3CH_16M 에서 개발·디버깅 → SV300_3CH_app_16M 으로 시험/출하**
- `_WDT_EN` 빌드는 태스크 감시로 리셋한다 — 감시 한도·NOR 파일 작업 배치 규칙은 §4.2
- app 프로젝트는 디버그보다 최적화가 높다(uvproj `Optim` 2 vs 1). ISR 이 갱신하는 변수는 반드시 `volatile` (2026-10-07 부팅 홀딩 사례)
- `src/fft.c` 는 **CP949** — UTF-8 로 저장하면 한글 주석이 깨진다
- 커밋 시 [FWUPDATE](FWUPDATE) 에 `YYYY/MM/DD : 내용` 추가 (CLAUDE.md 규칙). FW 버전·빌드일은 [meter.c](src/meter.c#L15) `FW_VER` / `FW_BUILD_*`

### 2.3 EMC(SDRAM 버스) 방사 저감 설정 — [board_sysinit.c](lpc_board/boards_43xx/board_sysinit.c) (26/11/25 `fb7a443`)
- **목적**: 방사시험 **102MHz** 대역(= 코어 204MHz ÷ 2 = SDRAM 클럭 `EMC_CLK` 기본파)과 SDRAM 클럭 링잉(오버/언더슈트)을 SW 로 낮춘다
- 파일 맨 앞 매크로 2개로 켜고 끈다(Keil Define 으로 덮어쓰기 가능)

| 매크로 | 기본값 | 동작 | 원복 |
|---|---|---|---|
| `EMC_IO_SLEW` | `0` | SDRAM 데이터 D0~D31·주소 A0~A14·제어(DYCS0·WE·CAS·RAS·CKE·DQM0~3) **약 56핀을 저속 slew** → 엣지 완만, 고조파·링잉 감소 | `SCU_MODE_HIGHSPEEDSLEW_EN` |
| `EMC_DISABLE_UNUSED_CLK` | `1` | 클럭 핀 **NXP 권장 구성(B)**: CLK0·CLK2 = FUNC5(`EMC_CLK01`/`EMC_CLK23`, 고속 slew 유지), **CLK1·CLK3 = FUNC1(CLKOUT)+pull-down** → EMC 클럭 토글 제거 | `0` = 구성(A) CLK0~3 모두 FUNC0 |

- ★**CLK2 는 끄면 안 된다**: 기판에 연결돼 있지 않아도 32비트 버스에서 **D16~D31 읽기 시점 기준**(read data capture clock)으로 쓰인다. CLK0 = D0~D15 기준 + SDRAM 클럭 구동
- CLK1·CLK3 의 CLKOUT 은 `CLK_BASE_OUT` 이 전원 꺼짐(`CLKINPUT_PD`, [sysinit_18xx_43xx.c](lpc_chip/chip_18xx_43xx/sysinit_18xx_43xx.c))이라 토글하지 않는다 — CLKOUT 을 다른 용도로 켜면 이 핀으로 나가므로 주의
- 바꾸지 않은 것: 이더넷 RMII 핀(고속 slew 유지), 클럭 지연 `EMCDELAYCLK`(CLK0_DELAY 5), SDRAM 타이밍. 핀 구동 세기(drive strength)는 EMC 핀 대부분이 지원하지 않고, 3.3V 신호 진폭은 SW 로 바꿀 수 없다
- **상태**: 커밋 당시 미컴파일 → 26/12/02 `SV300_3CH_app_16M` 0E 빌드, 사무실 장비(192.168.108.125)에 올려 부팅·계측·웹·NOR 동작 정상. **남은 것: 아래 2·4번**
  1. `SV300_3CH_app_16M` 0E/0W, 부팅·웹·파형·FFT(SDRAM `EXT_RAM` 버퍼) 정상
  2. SDRAM 32비트 읽기/쓰기 패턴 시험 — 특히 **상위 16비트(D16~D31)** 오류 없음
  3. 24시간 운전에서 리셋·HardFault 없음 (`hardfault_dump`)
  4. 방사 재측정: 102MHz 와 고조파(204·306MHz…) 레벨 비교. 이상 시 매크로를 하나씩 원복해 원인 분리
- 근본 대책은 HW 병행: `EMC_CLK` 직렬 종단 저항(22~47Ω, 드라이버 가까이), 클럭 배선 짧게·연속 GND 기준면

---

## 3. 메모리 사용 현황 (일정 마감 시 갱신)

> 기준: **2026-12-14**, 필드 타깃 `SV300_3CH_app_16M`(`SV300_3CH_app` 동일), 12/14 마감 커밋 빌드(리셋 원인·가동 시간 표시·부팅 재부팅 반복 대책·PQ 보관 60일 포함), 0E/2W(L6314W 무해).
> 수치 출처: `keil/<타깃>.map` 의 Load/Execution Region. NOR 사용량은 장비 콘솔 `DIR`(파일 합계·`bytes free`)로 확인한다.

### 3.1 내부 메모리 (LPC4357)

| 영역 | 주소 | 용도 | 크기 | 사용 | 남음 |
|---|---|---|---|---|---|
| Flash Bank A — 부트로더 | 0x1A000000 | `SV300_boot` (약 67KB, 섹터 0~8) | 128KB | 약 67KB | 앱 배치 경계 — 쓰지 않음 |
| **Flash Bank A — 앱** | 0x1A020000 | 펌웨어 코드·상수·초기값, 내장웹(gzip 36,616B) | 384KB (0x60000) | **362,152B** | **31,064B (30.3KB, 7.9%)** |
| Flash Bank B | 0x1B000000 | 미사용 | 512KB | 0 | 512KB — 앱 확장 후보(부트로더·scatter 변경 필요) |
| EEPROM | 0x20040000 | 교정값 `METER_CAL`(836B, `storeHwSettings`) | 16KB | 836B | 약 15.2KB |
| SRAM 0x2000 (RW_IRAM1) | 0x20000000 | RW/ZI 변수 | 64KB | 57,456B | 8,080B |
| SRAM 0x1000 (RW_IRAM2) | 0x10000000 | RW/ZI 변수 | 32KB | 24,688B | 8,080B |
| RTC 백업 레지스터 (REGFILE) | 0x40041000 | 리셋 원인 56~59(매직·사유·마지막 생존 시각·부팅 횟수, 12/14) — 배터리 유지, 부트로더 미사용 | 256B (64워드) | 16B | 240B |
| SRAM 스택 | 0x10082000 | MSP 스택 | 32KB | 32KB(고정) | — |

### 3.2 외부 메모리

| 장치 | 용도 | 크기 | 사용 | 남음 |
|---|---|---|---|---|
| **SDRAM** (0x28000000) | 힙 1MB(`ARM_LIB_HEAP`) + `RW_RAM1`(EXT_RAM: 파형·FFT·로그 버퍼, meter/iom/소켓/RTX/FS 변수) | 32MB | 힙 1MB + 5,727,080B = **약 6.46MB** | **약 25.5MB** |
| **SPI NOR** (HWV2 `MX25L12835F`) | RL-FlashFS(EFS) 전체: `settings.dat`, 알람·PQE 정의, PQ 주/일 보고서(`pq_q*`), 에너지 로그(15분·일·월), 트렌드, 파형 캡처, 이벤트 로그, `\system\snmp.d`(engineBoots), 웹 세션키·원격로그인 기록, 웹 사이드바 로고 `\system\logo.d`(최대 64KB, 11/19), FW 업로드 `usrApp.bin`(최대 1MB, 적용 후 앱이 삭제 12/02) | 16MB (구형 `MX25L1636E` 2MB 자동 대응) | 장비별 — 콘솔 `DIR` | 장비별 — 콘솔 `DIR` 끝줄 또는 **웹 Administration > System Status `NOR Free`**(12/02, 1시간 점검값) |
| **FRAM** (I2C `FM24CL64`) | 에너지 누적 `ENERGY_NVRAM` 교대 2슬롯: #1 0~1167, #2 4096~5263 (seq·쓰기 후 검증). 512(옛 2번째 위치)는 업데이트 첫 부팅 이전만 읽음 | 8KB | 2,336B | 5,856B |

- FRAM 의 수요(`storeDemandNVR` 2048~)·에너지 로그(`storeEnergyLogNVR` 1024~)는 **호출처 없음**(수요·에너지 로그는 NOR 파일로 저장). 다시 쓰면 에너지 #1(0~1167)·#2(4096~)와 겹치므로 위치 재배치가 먼저다.
- 내부 플래시 여유 추이: 11/16 57.9KB(gzip 적용 직후) → 11/18 45.1KB → 11/19 39.2KB(Feeder·로그 조회 API·로고 업로드·SV900 화면) → 11/20 34.6KB(설정·관리·PQ 화면 SV900, Report 주 선택) → 12/02 30.2KB(NOR 유지관리·웹 NOR 타일) → 12/14 29.4KB(리셋 원인 표시·대시보드 배치·Pre/Post 기본값)

### 3.3 NOR 파일시스템 유지관리 (26/12/02, [FS.c](src/FS.c) "NOR 파일시스템 유지관리")
- **배경(12/02 실기)**: 16MB NOR 에 파일 1.9MB 뿐인데 `0 bytes free` → egy15·수요·PQ 주간 파일 생성 실패·유실. RL-FlashFS EFS 는 64KB 블록 안 데이터가 모두 지워져야 회수하는데, 자주 다시 쓰는 작은 파일과 10분마다 덧붙이는 `pq_ql` 이 같은 블록에 섞여 어느 블록도 회수되지 않았다(GEMS3520 11/30 과 같은 원인)
- **안전한 다시 쓰기**: `fsSafeOpen`/`fsSafeClose` — 임시 파일(`이름_t`)에 다 쓴 뒤에만 옛 파일 삭제·이름 변경(공간 없으면 옛 파일 유지, `[FS] write FAIL … (old file kept)`). 끊긴 경우 `fsSafeOpenRead` 가 다음 읽기 때 복구(`[FS] recovered`). 대상: 에너지(15분·일)·수요·Max/Min·알람 상태·알람/이벤트 FIFO·이벤트 목록 정리·설정·알람/PQE 정의·SNMP engineBoots·**PQ 주간(qw)**. **새 파일을 "wb" 로 다시 쓰는 코드를 추가할 때는 이 함수를 쓴다**
- **감시·조각 모음**: FS_task 가 1시간마다 `ffree` → 4MB 미만이면 현지 03시대 하루 1회 `fdefrag`, 1MB 미만이면 즉시(6시간 간격). 콘솔 `DEFRAG` = 즉시 실행(`[FS] defrag ok rc=0 …ms, free A -> B KB`). 실행 중 FS_task 를 LLOW 로 내리고 FS·Shell·IOM 감시를 잠시 끔. FTP·FW 업로드·로고 파일이 열려 있으면 보류(`postponed`) — FTP 열기·닫기·삭제·이름 변경도 `fsFileLock` 안에서
- **실측(12/02 .125, 포맷 직후)**: DEFRAG 0.7초(파일 23KB)·2.6초(300KB 추가), FTP 업로드 중 `postponed` 확인. 조각 모음 중 정전은 미확인
- **실측(현장 10.10.1.66, 조각화 누적)**: 자동 조각 모음 12/03 03:14 OK 62.8초 3.2→14.2MB, 12/14 03:02 OK 63.6초 3.0→13.0MB(약 11일 간격). .125 는 조각 약 0.44MB/일
- **원격 확인**: 웹 Administration > System Status `NOR Free`·`NOR Checked`·`Last Defrag`·`Defrag Result`(`/api/fsinfo`, 웹은 FS 접근 없음)
- **PQ 로그 보관 60일**(`QUAL_KEEP_DAYS`, 12/14 90→60): `pq_ql` 주당 약 770KB(1채널) → 약 6.6MB. 90일이면 살아 있는 파일이 10MB 넘어 조각 모음 후에도 4MB 기준에 매일 걸린다. 한도 `FLASH_LOG_BUDGET_PQ` 11.5MB 는 유지(3채널 기록 장비는 재검토 — TODO)
- **★부팅 재부팅 반복(12/14 .125)**: 조각화된 NOR 에서 부팅 중 `initPQHeader` 의 파일 열기가 오래 걸려(DIR 6초 상태) REALTIME 인 Meter0 가 CPU 를 점유 → LED 태스크의 외부 WDT kick 이 끊겨 부팅마다 리셋. Meter0 는 `initPQHeader` 동안만 LOW 로 내려간다(§4.2)

### 3.4 리셋 원인·가동 시간 (26/12/14, [debug.c](src/debug.c) "리셋 원인·가동 시간")
- 웹 System Status `Last Reset`·`Up Since`(같은 `/api/fsinfo`), 콘솔 부팅 시 `[RST] cause=… ext=0x… lastAlive=… boot#n`
- 계획된 리셋은 직전에 RTC 백업 레지스터(REGFILE 56~59)에 사유 기록: `Reboot cmd`(웹·Modbus·콘솔·runFlag=0), `FW update`, `Factory reset`, `Task stall #Tid`(taskMonitor 감시 초과, 풀리면 지움)
- 사유가 없으면 RGU `RESET_EXT_STAT0`: EXT_RESET = `Ext reset`(외부 WDT 칩이 kick 못 받음 = 시스템 멈춤, 또는 리셋 버튼), BOD = `Brown-out`, 비트 없음 = `Power-on`(12/14 .125 전원 차단 실측 확인)
- 계획 없는 리셋은 `@마지막 생존 시각 (off 꺼져 있던 시간)` — LED 태스크가 1초마다 REGFILE 에 UTC 기록. off 수 초 = WDT·리셋, 길면 정전
- 부하: 부팅 시 레지스터 읽기 1회, 운전 중 1초 1회 레지스터 1워드 쓰기·tick 카운터 1개. **NOR 쓰기 없음**

---

## 4. 태스크 구조 · 우선순위

> RTX(RL-ARM) — `OS_TICK` 1ms, **`OS_ROBIN=0`**(같은 우선순위끼리 시간을 나누지 않음: 실행 중인 태스크가 대기·양보해야 다음 태스크가 돈다), 스택은 `stackSize` 인자와 무관하게 **모든 태스크 `OS_STKSIZE` 640워드(2.5KB) 고정**, `OS_TASKCNT` 30 ([RTX_Conf_CM.c](src/RTX_Conf_CM.c)).
> 생성: [app_main.c](src/app_main.c) `app_init()`(계측·FS·IOM·LED 등), [main.c](src/main.c)(네트워크 서버). 통합 이력·상세 분석: [document/SV300_쓰레드구조_분석.md](document/SV300_쓰레드구조_분석.md). 기준 2026-11-23.

### 4.1 우선순위 (숫자가 클수록 높음)
| 우선순위 | 태스크 | 역할 | 감시 한도 |
|---|---|---|---|
| **REALTIME (6)** | `meter` (Meter0_Task) | M0 ADE9000(SSP0) 계측 읽기 | 5초 |
| | `meter12` (Meter12_Task) | M1·M2 ADE9000(SSP1 공유) 계측 읽기 — 한 태스크만 SSP1 접근 | 5초 |
| **HHIGH (5)** | `wave` (Wave_Task) | 파형 캡처(WFB, DMA) | 5초 |
| | `LED` (ledTask) | 100ms 하트비트 + **`taskMonitor()`(WDT 클리어)** | 5초 |
| | CycloneTCP net 태스크 | TCP/IP 스택·RSTP(`NET_TASK_PRIORITY`) | — |
| **HIGH (4)** | `metering` (Metering_Task) | RMS 로그·PostScan·에너지 통합 + 알람 판정(`alarmProc`)·Max/Min 자동 초기화 | 5초 |
| **NORMAL (3)** | `cmd` (CmdProc_Task) | Modbus 명령(78xx) 처리 | 5초 |
| | Modbus TCP 서버 · SNMP 에이전트(사용 시) | CycloneTCP 기본값 | — |
| | `IpScan` · `Proxy` | IP 검색 응답 · 프록시 | — |
| **LOW (2)** | `FS` (FS_task) | 파일 I/O 큐(`fsQ`), 설정 저장, 트렌드(`trendTick`)·PQ(`pqIoTick`)·에너지(`egyIoTick`) 기록, 로그 용량 정리 | **25초** |
| | `iom` (IOM_Task) | DI·키·온도, 1ms 주기. 1초 넘게 못 돌면 `[LOWLAG]` 출력 | **15초**(11/20) |
| | **웹서버**(web.c, CycloneTCP HTTP :80) — 리스너 1 + 커넥션 2(`HTTP_SERVER_MAX_CONNECTIONS`) | 내장웹·API 응답, 로그인 세션, 원격 서명링크(검증 중만 LLOW) | 감시 안 함 |
| | FTP 서버 · `MQTT` · `snmpTrap`(사용 시) | 네트워크 서비스 | — |
| **LLOW (1)** | `shell` (Shell_Task) | UART 콘솔 | **15초**(11/20) |
| | `fft` (FFT_Task) | THD·고조파, 3초 주기(11/20) | 감시 안 함 |
| | `SNTP`(사용 시) | 시각 동기(기본 우선순위) | — |

- 시험 모드(`etc.testMode`=1)는 `TMODE`(LOW)·FS·Metering·cmd 만 만들고 meter·wave·fft 는 만들지 않는다
- 원격 서명링크 검증(Ed25519) 동안 웹 커넥션은 잠시 LLOW 로 내려 계측·FS 를 방해하지 않는다

### 4.2 감시(워치독)와 작업 배치 규칙
- `_WDT_EN` 빌드: LED 태스크가 100ms 마다 `taskMonitor()` — 등록 태스크의 루프 카운트가 한도 동안 0 이면 `@@ wdtError, ix=<Tid>` 를 찍고 WDT 클리어를 멈춰 리셋. `ix` 는 [meter.h](src/meter.h) `Tid_*`(1=Shell, 3=Wave, 5=Metering, 7=Meter, 8=Meter2, 9=Fs, 11=Iom, 13=CmdProc, 14=Led)
- 한도 = `_enableTaskMonitor(id, n)` 의 n×100ms. `errCnt` 가 uint8 이라 **최대 250(25초)**
- **같은 우선순위 기아**: `OS_ROBIN=0` 이라 LOW 태스크가 오래 돌면 같은 LOW(IOM·웹·FTP)와 LLOW(Shell·FFT)가 멈춘다 — 웹 응답 끊김·감시 초과 리셋의 원인
- **NOR 파일 작업은 FS_task 에서만**. REALTIME·HIGH 태스크는 스냅샷·플래그만 세우고 FS_task 가 기록한다(Meter0 에서 `ffind` 로 25초 정지했던 사례, 11/05 이관). 부팅 초기화처럼 피할 수 없으면 그 동안 `os_tsk_prio_self(LOW)` 로 낮춘다 — LED 태스크(HHIGH)가 외부 WDT 를 kick 해야 한다(12/14 Meter0 `initPQHeader` 부팅 재부팅 반복 사례)
- NOR EFS `ffind` 는 1회 수 초 → 반복 루프마다 `FS_FIND_YIELD()`(감시 카운트 + 1 tick 양보), 존재 확인은 `fopen("rb")`, 용량 정리는 하루 1회(11/20 트렌드 저장으로 무한 리부팅 사례)
- 부하 확인: 콘솔 `CPU`(부하율 + 태스크별 호출 누적), 기아 확인: `[LOWLAG]` 로그
- NOR 조각 모음(`fdefrag`, 한 번의 긴 호출) 동안 FS_task 는 LLOW 로 내려가고 FS·Shell·IOM 감시를 잠시 끈다 — 그동안 콘솔 응답 없음(§3.3)

---

## 5. 펌웨어 업데이트
| 방법 | 절차 |
|---|---|
| **내장웹** | Administration > Firmware Update → `.bin` 선택 → Upload → Apply & Reboot (admin) |
| **confWebApp** | Maintenance > Firmware Update (SV300 전용) — 같은 동작 |
| 수동 | FTP(`ftpuser` / `7300`) 로 `usrApp.bin` 업로드 → Modbus holding **7798 = 0x1234**(reboot) |
| 부트로더 셸 | 앱 없음·업데이트 이미지 없음이면 부트로더 셸 — **DHCP(실패 시 link-local)·`sv300-<SN>.local`**, FTP 계정 **`admin` / `ntek`** 로 `usrApp.bin` 업로드 후 리셋 |

- 부트로더(`SV300_boot`)는 부팅마다 NOR `usrApp.bin` 을 읽어 서명(APP_SIGN)만 확인하고 내부 플래시와 다르면 굽는다(전체 CRC 없음). **앱이 부팅하면 `usrApp.bin` 을 지운다**(12/02, `[FW] usrApp.bin deleted`) — 남아 있으면 NOR 손상 시 깨진 이미지를 굽고, ULINK 로 올린 앱을 옛 버전으로 되돌린다
- 업데이트 직후 웹 Firmware Update 상태는 "파일 없음" — 결과는 FW 빌드일로 확인
- 디버그 타깃(`SV300.uvproj`)은 0x1A000000 부터 512KB 를 써서 부트로더를 덮는다 → 필드 구성으로 되돌릴 때 부트로더 hex(Erase Full Chip) + `usrApp.bin`

- 업로드 이미지는 크기(1KB~1MB)와 서명(offset 28 = `0x5A5A5A5A`)을 검사한다. 리부팅 후 부트로더가 내부 flash 에 굽는다
- 굽는 동안 전원을 끄지 않는다

---

## 6. 기본 설정 · 접속

### 6.1 공장초기화 기본값
| 항목 | 값 |
|---|---|
| DHCP | **ON**(7110=1). DHCP 응답이 15초 안에 없으면 **AutoIP 169.254.x.x** 로 동작(DHCP 는 계속 재시도, 받으면 AutoIP 해제) — PC 1:1·데이지체인 첫 접속용(11/17) |
| 고정 IP / Subnet / Gateway (DHCP OFF 시) | 192.168.9.**124** (`DTEST` 빌드는 125) / 255.255.0.0 / 192.168.1.1 |
| DNS | 168.126.63.1 |
| Modbus TCP | ON(7150) / 502 |
| MQTT · SNMP · Remote Link(7420) | OFF |
| Timezone(7402) | 540분(서울) — 장치 시계는 UTC, 화면·파일 날짜·일/주/월 경계에만 더한다(§8) |
| Max/Min 자동 초기화(7752) | **3 = Monthly**(0=None, 1=Daily, 2=Weekly = PQ Report Start Day 기준) — 11/20 구현, 종전엔 동작 안 함 |
| 호스트명(mDNS) | `sv300-<SN>.local` (SN 9자리, 예 `sv300-250102003`) — sysName·DHCP·LLMNR 동일. 제품 라벨 접속 주소 |
| 현재 IP 확인 | 내장웹 Setup > General > Communication **Current IP**(실제 사용 주소, AutoIP 는 "(Auto IP)") — 아래 IP Address 칸은 고정 IP 설정값 |

### 6.2 계정
| 대상 | 계정 | 권한 |
|---|---|---|
| 내장웹 | `ntek` / `0300` | admin (설정·명령·FW 업데이트) |
| 내장웹 | `sv300` / `0000` | viewer |
| FTP | `ftpuser` / `7300` | 파일 R/W |

> 웹 세션은 서명 쿠키라 장비를 재부팅해도 재로그인이 필요 없다.
> 원격 대시보드 **서명링크**(Ed25519 + 장비 nonce, `/auth/remoteNonce`·`/dashboard/`)는 7420=1 일 때만 동작(기본 OFF). 계정 ntek/sv300 동일 권한, 접속 기록은 General 'Remote Link' 카드

### 6.3 설정 저장 규칙
- 웹/Modbus 로 설정을 쓰면 RAM 에만 반영된다 → **Save Settings(holding 7799 = 0x1234)** 로 flash 영속화
- 일부 설정(네트워크, Modbus TCP 사용, MQTT 사용, SNMP 사용 여부·버전 등)은 **재부팅 후 반영**
- **Init Settings(7814)** / 콘솔 `INITDB` = settings.dat 공장초기화 후 리셋. **교정값(FRAM METER_CAL)·알람설정·PQ 이벤트 정의·에너지는 보존**
- 설정 백업/복원: confWebApp Maintenance > Config Import / Export (Main+Channel 레지스터 블록 JSON)

### 6.4 디버그 콘솔 (UART 115200 8N1)
| 명령 | 용도 |
|---|---|
| `DEVINFO` · `HWVER <n>` | 장치정보 / HW 버전 설정 |
| `SNSET <SN>` | 시리얼번호 설정 (`MACSET` 아님 — MAC 은 CPU UID 로 매 부팅 생성) |
| `MODEL <n>` | HW 모델 0=3CH / 1=2CH (METER_CAL 저장) |
| `TIME` | 시각 확인/설정 |
| `INITDB` · `REBOOT` | 설정 공장초기화 / 재시작 |
| `SAVECAL` | 교정값 저장(내부 EEPROM `METER_CAL`) |
| `SAVEENG` | 에너지 누적값 FRAM 즉시 저장 |
| `INITQUAL` | PQ(EN50160) 로그·주간 보고서 삭제 예약 — `initqual.d` 생성, **다음 부팅** 시 M0~M2 현재 주 `pq_ql`·`pq_qw` 삭제 |
| `CPU` | CPU 부하율(500ms) + 태스크별 호출누적 |
| `METER` | M0 전압·전류 간단 출력 |
| `THD` · `FFTTEST` | THD 즉시출력 / Goertzel vs CZT 대조 |
| `INDIAG` | In(ZCT)·Ig 계측 경로 진단 — 칩별 CT2·ZCT Type·igscale·Ingain·오프셋·raw→In 단계값 (11/10) |
| `SNMPCFG` | SNMP 설정 확인 — 동작값(run) / 저장값(saved, **비밀번호 원문·길이 포함**) / 저장 대기값(edit) (11/18) |
| `SPICRC` | ADE9000 SPI 읽기 CRC·에코 통계 (11/16) |
| `ADST [ch]` · `ADCH <ch> <0/1>` | ADE9000 칩별 SPI 상태(chipId·fail·retry) / CS 핀 수동 제어(M0=SSP0, M1·M2=SSP1) |
| `ETH` · `ETHRST` | 이더넷 수신 누락 프레임 통계 (11/17) / PHY(KSZ8863) 리셋 핀 펄스 |
| `TRVTRG` · `TRCTRG` | 파형 캡처 수동 트리거(전압 / 전류) |
| `DEBUG <n>` · `FDON` / `FDOFF` | 디버그 출력 레벨 / 게이트웨이 디버그 출력 켬·끔 |
| `DIR` · `TYPE` · `DEL` · `REN` · `COPY` · `FORMAT` | 파일시스템 (`DIR` 끝줄 = NOR 남은 용량, §3.2) |
| `DEFRAG` | NOR 조각 모음 즉시 실행 — FS_task 가 실행, 소요 시간·남은 공간 전후 출력, 파일 열려 있으면 `postponed` (12/02, §3.3) |
| `VG` · `IG` · `PH` · `WG` · `CLRVG` · `CLRIG` · `CLRPH` · `CLRWG` · `DCOS` · `CLROS` | 콘솔 교정·초기화(아래 §7 웹 교정 권장) |

- 종전 `WVF`(파형 스파이크 추적)는 제거됨. `BL+`/`BL-`(LCD 백라이트)는 SV300 LCD 없음 — 동작 안 함

---

## 7. 교정(튜닝)

confWebApp **Calibration** 화면(SUPER ADMIN)에서 **채널 단위**로 교정한다.
Channel 1~3 = 미터칩 M0~M2, 각 채널 3상 = Feeder 1~3 / 4~6 / 7~9. 채널 안의 상(L1~L3)은 각자 따로 보정값을 계산한다.

### 7.1 레지스터 · 명령 코드
| 레지스터 | 내용 |
|---|---|
| 7800 / 7801~7803 | 교정 명령 ALL / Channel 1~3 (값 = code) |
| 7810 | V-ref (1 = 1V) |
| 7811 | I-ref (1 = 0.1A) |
| 7812 | In-ref (1 = 0.1A) |
| 7813 | Temp-ref (1 = 1℃, 미설정 시 25℃) |

| code | 동작 | code | 동작 |
|---|---|---|---|
| 0 | CAL MODE ON | 11 | CAL MODE OFF |
| 1 / 5 | V Cali / Init | 12 | 교정값 저장(FRAM) |
| 2 / 6 | I Cali / Init | 13 / 14 | Upp(선간) Cali / Init |
| 3 / 7 | Power Cali / Init | 15 / 16 | DC offset Cali / Init |
| 4 / 8 | Phase Cali / Init | 17 / 18 | Temp Cali / Init |
| 9 / 10 | In Cali / Init | | |

- CAL MODE ON(code 0) 상태에서만 1~10·13~18 이 동작한다. 교정 결과는 RAM → code 12 로 저장
- confWebApp **WRITE** = 7810~7813 기록 + code 0 (Cali/Init 전송 시 자동 선행), **SAVE** = code 12 + code 11

### 7.2 보정값이 저장되는 단위 (절차의 근거)
| 보정 | 저장 단위 | 의미 |
|---|---|---|
| 전압 VGAIN | 채널 × 상 × **전압입력 L1/L2/L3** × PT2 범위 | 같은 상 채널이라도 L1·L2·L3 입력마다 따로 → **1P2W(L1)/(L2)/(L3) 3회 교정** |
| 전류 IGAIN | 채널 × 상 | 결선 무관 → 1회 |
| 위상 PHCAL | 채널 × 상 | 결선 무관 → 1회, 단 각 상 전류가 **자기 상 전압**과 짝지어져야 함 |
| 전력 APGAIN | 채널 × 상 | 결선 무관 → 1회. W·VAR·VA·전력량에 함께 적용 |

- 1P2W(Lx) 는 피더 전류채널에 Lx 전압을 연결(ADC_REDIRECT)하므로 **결선 변경 후 재부팅해야 반영**된다
- PT2 ≥150 / <150 은 별도 게인표다 — 현장에서 쓰는 PT2 범위로 교정한다(둘 다 쓰면 둘 다)
- 3P4W 는 상 j 에 Lj 입력 → 1P2W 3회 교정으로 함께 커버된다

### 7.3 준비
- 정전압·정전류 소스 3상: 전압 정격(예 110V), 전류 정격(예 1A), **전류 위상 60° 지상**(I 가 V 보다 늦음)
  - RCJB-903S 는 **−60°** 로 입력. 소스 표기는 장비마다 다르므로 아래 위상 확인으로 판단한다
  - 소스는 교정 내내 이 상태로 둔다 (전압·전류 교정은 위상과 무관)
- 소스 주파수 = 장비 FREQ 설정(7520), CT 설정(CT1·CT2 종류)이 실제와 같을 것
- CT_100mA 전류 PGA 는 **1x**(10/19 검토한 2x 안은 채택하지 않음)

### 7.4 절차
> ★ 장비의 CAL MODE·기준값은 RAM 이라 **재부팅하면 지워진다**. confWebApp 은 기준값을 **브라우저에 저장**해 두고
> Cali/Init/ALL CLEAR 를 누를 때마다 **기준값 + CAL MODE ON 을 자동으로 다시 보낸다** — 재부팅 후 WRITE 를 따로 누를 필요 없다.
> (WRITE 는 기준값 확인용. 다른 PC·브라우저에서는 기준값을 다시 입력)
>
> ★ **전압·전류·위상·In 보정은 기존 값에 누적**(26/11/10, `gainCompose`·위상 각도 합산)되므로 Cali 를 다시 눌러도 원래대로 돌아가지 않는다. 단 **Power 는 덮어쓰기** — 교정된 상태에서 Cali 를 또 누르면 잔여오차(≈0)로 덮어써 원래대로 돌아가므로 **1회만** 누른다.
> ★ Init·Cali 직후에는 측정값이 새 보정으로 갱신될 때까지 **2초 이상 기다린 뒤** 다음 교정. 위상 교정은 진상·CT 역결선이면 그 상을 `REJECT`(TODO 3.7)

**공통 시작**
1. Calibration 화면 Feeder Range **1~9**, Reference 에 튜닝 전압·전류, Phase **60** 입력

**① 전압 튜닝 (L1 → L2 → L3, 3회)**
1. Configuration > Feeder > PT: 피더 1~9 를 모두 **1P2W(L1)** → Save → Administration > Reboot
2. 재부팅 후 Calibration > Voltage **Init** → V 값이 바뀔 때까지 2~3초 대기 → **Cali** 1회 → 피더 V 가 기준값 Error(%) 이내인지 확인 → **SAVE**
3. 피더 1~9 를 모두 **1P2W(L2)** 로 바꿔 1~2 반복
4. 피더 1~9 를 모두 **1P2W(L3)** 로 바꿔 1~2 반복

**② 전류 튜닝**
1. Configuration > Feeder > PT: 피더를 **1P2W(L1), 1P2W(L2), 1P2W(L3)** 순서로 반복 설정(피더 1·4·7=L1, 2·5·8=L2, 3·6·9=L3) → Save → Reboot
   - 각 상 전류가 자기 상 전압과 짝지어져 ③ 위상 튜닝을 같은 설정으로 이어서 할 수 있다
2. 재부팅 후 Current **Init** → 2~3초 대기 → **Cali** 1회 → I 확인 → **SAVE**
   - 측정값이 기준과 **20% 이상** 차이 나는 상은 보정하지 않고 건너뛴다 → CT 설정·결선부터 확인

**③ 위상 · 전력 튜닝** (② 설정 그대로, 소스 60° 지상 그대로, 재부팅 없음)
1. 교정 전 확인: **PHASE(I) ≈ 300°**(= −60°, 지상) · **VAR 이 +** · W ≈ V·I·0.5 (110V·1A → 약 55W / +95var)
   - PHASE(I) ≈ 60° · VAR − 이면 **진상** → 소스 위상 부호를 바꾼다. 이 상태에서 Cali 하면 120° 오차로 계산돼 PHCAL 이 크게 틀어진다
   - 장비는 반시계(+) 각도 표시: V1=0°, V2≈240°, V3≈120°
2. Phase **Init** → 2~3초 대기 → **Cali** 1회 → **SAVE**
   - 위상이 이미 맞으면(atan(VAR/W) ≈ 60.0°) 눌러도 변화가 거의 없다 — 정상
3. Power **Init** → 2~3초 대기 → **Cali** → **SAVE**
   - 기준 = 피상전력: (V-ref × I-ref) / VA 로 전력 게인을 맞춘다. VA 는 위상과 무관하므로 **60° 상태 그대로** 누른다
   - 현재 펌웨어 `setGainW` = V·I / √(P²+Q²)(11/06) — 위상과 무관하므로 60° 그대로 교정한다
   - **덮어쓰기** 방식이라 Cali 는 1회만(두 번 누르면 원래대로 돌아감)
   - 기준 대비 20% 넘게 차이 나는 상은 건너뛴다
4. 검증: **W 가 V·I·cos60° 의 Error(%) 이내**(노란 칸 없음), VA ≈ V·I, VAR ≈ V·I·sin60°
   - 2026-10-19 실기: Power Cali 후 0.5% 이내 확인
   - PHASE(I) 표시는 영점교차 측정이라 ±1~2° 흔들릴 수 있다 — 합격 판정은 W 로 한다
5. 끝나면 피더 결선을 현장 설정으로 되돌리고 Save → Reboot

**④ 그 밖의 교정 (필요 시)**
- Neutral(In): 중성선 기준전류 인가 후 Cali
- Temp: 실온에서 Cali (기준온도 = Temp-ref)
- 마지막에 **REPORT** 로 엑셀 성적서

### 7.5 검토: 상별(L1~L3) 튜닝값 저장 (2026-10-16)
단상 피더는 채널의 어느 CT 슬롯에든 L1·L2·L3 중 아무 전압이나 물릴 수 있으므로, 전압 보정값을 입력 상(L1~L3)별로 나눠 둔다.

**저장 — 정상**
- ① 은 피더 9개를 모두 같은 결선(1P2W Lx)으로 두므로 `setGainU` 가 채널마다 고르는 결선 = Lx 로 맞다 → `vgain[채널][슬롯][Lx][PT2]` 에 슬롯별로 저장
- 1P2W 에서도 슬롯별 전압 U[0..2] 를 그대로 유지(ADC_REDIRECT)하므로 슬롯마다 따로 계산된다
- Voltage **Init** 은 현재 Lx 칸만 지운다 → L2·L3 단계가 앞 단계 결과를 지우지 않는다
- 단계마다 **SAVE** 가 필수 — SAVE 없이 재부팅하면 그 단계 결과가 사라진다
- 전류(`igain[채널][슬롯]`)·위상(`phcal[채널][슬롯]`)은 결선과 무관하게 슬롯별 저장. 위상은 에너지를 0 으로 지우기 **전** 값(`cntl.wh/varh`)으로 계산하므로 1P2W 의 L2·L3 슬롯도 정상

**적용(읽기) — 2026-10-16 수정 (`91ed84c` 로 main 반영, 실기 검증 TODO 3.1·3.2)**
1. **슬롯별 입력상으로 전압 보정값 선택**: `uGainSel()` 이 `buildFeederMap` 으로 슬롯을 쓰는 피더를 찾아 그 피더의 입력상(Z)·PT2 칸을 고른다. `writeGainU`·`setGainU`·`clrGainU`·`setGainUpp`·`clrGainUpp`·파형 스케일이 같은 칸을 쓴다 → 피더별 L1/L2/L3 혼합 단상 결선에서도 튜닝한 칸이 적용된다 (종전: `db.pt[채널 번호]` 하나로 골라 채널 2·3 은 피더 2·3 결선을 봤다)
2. **1P2W 2·3번 슬롯 전력·전력량 복구**: 1P2W 를 '미터 1개 = 피더 1개'로 보던 옛 코드의 `i != 0` 지움을 삭제([ade9000.c](src/ade9000.c) 전력, [meter.c](src/meter.c) energy_scan) → 피더 2·3·5·6·8·9 의 W·VAR·VA·전력량·수요 표시
   - ※ 이 수정 이전 펌웨어로 운용한 1P2W 피더 2·3·5·6·8·9 의 누적 전력량은 0 이었다

### 7.6 검토: Power 교정이 필요한 이유 (2026-10-19 검토 — `setGainW` VA 방식은 11/06 반영, 누적은 미채택·PGA 2x 미채택)
- 위상 교정 후에도 W·VAR·VA 가 모두 약 **−2.3%** 였다. 실제 위상각 atan(VAR/W) 은 60.0±0.06° 로 정상 → 위상이 아니라 **전력 크기** 문제
- 전력 레지스터는 PWR_TIME+1 = 8000 샘플 누적을 8192 로 나눈 값으로 보이며(8000/8192 = 0.977), 이를 보정하는 `*8192/8000` 이 `scalePowerAcc`·`scaleEnergy` 에서 주석 처리돼 있다(GEMS7100 도 동일). 이 차이를 **Power Cali(APGAIN)** 가 흡수한다 — 전력량도 함께 맞는다
- `setGainW` 를 V·I/W(PF=1 전용) → **V·I/VA(위상 무관)** 로 변경해 60° 상태에서 바로 교정한다(11/06 반영, 덮어쓰기 유지)
- (미채택) CT_100mA 전류 PGA 1x → 2x 안 — 현재 1x 유지

---

## 8. 주요 명령 레지스터 (holding, 값 0x1234)
| 주소 | 명령 | 비고 |
|---|---|---|
| 7788 | UTC Time | uint32, **UTC epoch**(11/20~, 장비 RTC 도 UTC) |
| 7798 | Reboot | |
| 7799 | Save Settings | |
| 7814 | Init Settings | 공장초기화 |
| 7816~ / 7820~ / 7824~ | Clear demand / minmax / energy (ALL, #1~3) | energy 는 0x5678 = 편집값 적용 |
| 7828~ / 7832~ | Clear alarm / event | |
| 7844~ / 7848~ | Alarm / Event Ack | |

> 시각 규약(26/11/20~): 장치 시계·기록 시각·Modbus 시각은 **UTC epoch**. 화면·파일 날짜·일/주/월 경계는 UTC + Timezone(7402).
> 코드: epoch→현지 날짜는 `uLocalTime()`(+`TZ_SEC`), 현지 날짜→epoch 는 `mktime() - TZ_SEC`. 외장 RTC 변환에는 `uLocalTime` 을 쓰지 않는다(재부팅 +9h 사례). 11/20 이전 장비는 SNTP·시각 설정 1회로 정상화.
> 주소는 `MBAD_SET_TS`(7788) 기준 고정 — [meter.h](src/meter.h) 컴파일 타임 검사(`mbad_cmds_check`)로 구조체가 밀리면 빌드 에러.

---

## 9. 통신 설정 (holding 7110~7519, 2026-10-28 재배치)
| 주소 | 묶음 | 주요 항목 |
|---|---|---|
| 7110~7149 | Ethernet | DHCP 7110, IP 7111, Subnet 7115, Gateway 7119, DNS 7123, 호스트명 7127(16워드) |
| 7150~7159 | Modbus | **TCP 사용 7150**(기본 ON, 재부팅 후 반영), 포트 7151, Unit ID 7152, layoutVer 7159(내부값) |
| 7160~7289 | MQTT | 사용 7160(재부팅 후), 포트 7161, 주기 7162(10~300초), QoS 7163, retain 7164, keepalive 7165, 브로커 7168(32워드, IP/도메인), ClientID 7200(빈 값 = `sv300-<SN>`), user 7216, pass 7232, topic 7248(빈 값 = `sv300/<SN>/data`) |
| 7290~7399 | SNMP | 사용 7290, 버전 7291, Trap 7292, Trap IP 7293, v3 인증 7297(0=SHA-1 기본, 1=SHA-256, 11/18), 문자열 7300~7395 — 상세 [snmp.md](snmp.md) |
| 7400~7419 | SNTP | 사용 7400, 주기 7401(분), Timezone 7402(분, 서울 540), 서버 7403(16워드, IP/도메인) |
| 7420 | Remote Link | 원격 대시보드 서명링크 사용(0=OFF 기본, 저장 즉시 반영, 11/16) |
| 7421~7519 | 예약 | 99워드 |

- 문자열은 1워드 = 2글자, **하위 바이트가 앞 글자**, NUL 종료 (confWebApp 코덱 word_order=big·byte_order=little)
- 비밀번호(MQTT·SNMPv3)도 Modbus 로 읽고 쓸 수 있다. MQTT TLS 미지원
- 설정 필드 주소는 `MBAD_SET_FIELD(comm.xxx)`(offsetof) 로 계산 — 메모리맵 `memorymap/SV300 memory map_261120.xlsx`
