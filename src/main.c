/**
 * @file main.c
 * @brief Main routine
 *
 * @section License
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Copyright (C) 2010-2024 Oryx Embedded SARL. All rights reserved.
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software Foundation,
 * Inc., 51 Franklin Street, Fifth Floor, Bos
 ton, MA  02110-1301, USA.
 *
 * @author Oryx Embedded SARL (www.oryx-embedded.com)
 * @version 2.4.4
 **/


//Dependencies
#include <stdlib.h>
#if 1    // NXP
   #include "lpcxpresso_4337.h"
#else
   #include "sam.h"
   #include "same54_curiosity_ultra.h"
#endif   // NXP

#include "core/net.h"0

#if 1    // NXP
   #include "drivers/mac/lpc43xx_eth_driver.h"
   #include "drivers/phy/lan8720_driver.h"
#else
   #include "drivers/mac/same54_eth_driver.h"
#endif   // NXP

#include "drivers/switch/ksz8863_driver.h"
#include "drivers/switch/lan9303_driver.h"
#include "rstp/rstp.h"
#include "dhcp/dhcp_client.h"
#include "ipv4/auto_ip.h"
#include "ipv4/auto_ip_misc.h"
#include "mdns/mdns_responder.h"
#include "ipv6/slaac.h"
#include "snmp/snmp_agent.h"
#include "mibs/snmp_mib_module.h"
#include "mibs/snmp_mib_impl.h"
#include "mibs/bridge_mib_module.h"
#include "mibs/bridge_mib_impl.h"
#include "mibs/rstp_mib_module.h"
#include "mibs/rstp_mib_impl.h"
// modbus server
#if 1
   #include "modbus/modbus_server.h"
   //Application configuration
   #define APP_MODBUS_SERVER_PORT 9502
   #define APP_MODBUS_SERVER_TIMEOUT 600000
   #define APP_MODBUS_SERVER_KEEP_ALIVE_IDLE 10000
   #define APP_MODBUS_SERVER_KEEP_ALIVE_INTERVAL 5000
   #define APP_MODBUS_SERVER_KEEP_ALIVE_PROBES 4
#endif

#if 1
   #include "sntp/sntp_client.h"
   #include "date_time.h"
#endif

#if 1    // NXP
	#include "smi_driver.h" // for SMI protocol
#else 
   #include "spi_driver.h"
#endif   // NXP   
#include "debug.h"
#include "proxy.h"
#include "web.h"
#include "snmp_trap.h"
#include "snmp_cfg.h"
#include "mqtt_app.h"

extern volatile uint8_t g_meterReady;   /* 계측 준비완료(Modbus 통신 허용) — meter.c 정의. 웹은 게이트 없음 */


#if 1	// IP Scan Listener(cskang)
	#include "ipv4/ipv4.h"
	#define MULTICAST_IP "238.0.100.1"  // 예제 멀티캐스트 주소
	#define MULTICAST_PORT 5050             // 예제 멀티캐스트 포트
	#define KEY_V0	"*get_network_info*"
	#define KEY_V1	"@get_network_info@"
	static uint8_t mcast_rb[64];
	static uint8_t mcast_tb[64];	
	extern void getMeterInfoV0(uint8_t *sb);
	extern void getMeterInfoV1(uint8_t *sb);
#endif

//Ethernet interface configuration
#define APP_IF_NAME "eth0"
#define APP_MAC_ADDR "00-AB-CD-54-20-00"

//#define APP_USE_DHCP_CLIENT ENABLED
#define APP_USE_DHCP_CLIENT DISABLED
#define APP_IPV4_HOST_ADDR "192.168.8.102"
#define APP_IPV4_SUBNET_MASK "255.255.255.0"
#define APP_IPV4_DEFAULT_GATEWAY "192.168.8.1"
#define APP_IPV4_PRIMARY_DNS "168.126.63.1"
#define APP_IPV4_SECONDARY_DNS "8.8.8.8"

#define APP_USE_SLAAC ENABLED
#define APP_IPV6_LINK_LOCAL_ADDR "fe80::5420"
#define APP_IPV6_PREFIX "2001:db8::"
#define APP_IPV6_PREFIX_LENGTH 64
#define APP_IPV6_GLOBAL_ADDR "2001:db8::5420"
#define APP_IPV6_ROUTER "fe80::1"
#define APP_IPV6_PRIMARY_DNS "2001:4860:4860::8888"
#define APP_IPV6_SECONDARY_DNS "2001:4860:4860::8844"

//Application configuration
#define RSTP_BRIDGE_NUM_PORTS 2

//Global variables
RstpBridgeSettings rstpBridgeSettings;
RstpBridgeContext rstpBridgeContext;
RstpBridgePort rstpBridgePorts[RSTP_BRIDGE_NUM_PORTS];
DhcpClientSettings dhcpClientSettings;
DhcpClientContext dhcpClientContext;
AutoIpSettings autoIpSettings;
AutoIpContext autoIpContext;
/* DHCP 응답이 이 시간 안에 없으면 AutoIP(169.254.x.x) 시작 — DHCP 는 계속 재시도 */
#define APP_DHCP_AUTOIP_TIMEOUT 15000
#define APP_AUTOIP_ADDR_INDEX   1	/* net_config.h IPV4_ADDR_LIST_SIZE 2 — [0]=DHCP */
SlaacSettings slaacSettings;
SlaacContext slaacContext;
SnmpAgentSettings snmpAgentSettings;
SnmpAgentContext snmpAgentContext;

/* SNMPv3 USM 난수(AES salt 초기값 등) — 에이전트가 v3를 허용하면 필수 */
static error_t snmpRandCallback(uint8_t *data, size_t length)
{
   netGetRandData(data, length);
   return NO_ERROR;
}

extern const char *getNtpServer(void);
extern uint16_t getNtpInterval();
extern int16_t  getTimeZone();
extern uint16_t getModbusPort();
extern int mbTcpEnGet(void);
extern void     setMeterIpAddr(uint32_t);
extern OsTaskId getW5500TaskId();
extern void Sntp_Set(int v);

#if 1 // modbus server
   ModbusServerSettings modbusServerSettings;
   ModbusServerContext modbusServerContext;
   //Forward declaration of functions
   error_t modbusServerOpenCallback(ModbusClientConnection *connection,
      IpAddr clientIpAddr, uint16_t clientPort);

   void modbusServerLockCallback(void);
   void modbusServerUnlockCallback(void);

   error_t modbusServerReadCoilCallback(const char_t *role, uint16_t address,
      bool_t *state);

   error_t modbusServerWriteCoilCallback(const char_t *role, uint16_t address,
      bool_t state, bool_t commit);

   error_t modbusServerReadRegCallback(const char_t *role, uint16_t address,
      uint16_t *value);

   error_t modbusServerWriteRegCallback(const char_t *role, uint16_t address,
      uint16_t value, bool_t commit);
   
   extern int readMemCb(int address, uint16_t *value);
   extern int readMemCbMb(uint16_t address, uint16_t *value);   /* 계측 게이트 적용 Modbus/TCP 읽기 */
   extern int writeMemCb(int address, uint16_t value);
#endif
	 
#ifdef _FTP_SERVER
   //Application configuration
   #define APP_FTP_MAX_CONNECTIONS 4
   
	#include "ftp/ftp_server.h"
	FtpServerSettings ftpServerSettings;
	FtpServerContext ftpServerContext;
   FtpClientConnection ftpConnections[APP_FTP_MAX_CONNECTIONS];
   
   uint_t ftpServerCheckUserCallback(FtpClientConnection *connection,
      const char_t *user);

   uint_t ftpServerCheckPasswordCallback(FtpClientConnection *connection,
      const char_t *user, const char_t *password);

   uint_t ftpServerGetFilePermCallback(FtpClientConnection *connection,
      const char_t *user, const char_t *path);
#endif // _FTP_SERVER
   
#if 1
   void init(void);
   void db_init(void);
   void app_init(void *);
   void Timer1_Init(int);
   extern void tickSet(uint32_t sec, uint32_t msec, uint32_t mode);
   int  dhcpModeGet();
   int  snmpEnGet();
   int  snmpVerGet();
   void ipAddrGet(char *);
   void subnetMaskGet(char *);
   void gatewayIpGet(char *);
   void priDnsIpGet(char *);
   void secDnsIpGet(char *);
   void macAddrGetStr(char *);
#endif   

#if 1
   SntpClientContext sntpClientContext;   
#endif
 
/**
 * @brief I/O initialization
 **/
void ioInit(void)
{
   //Enable GPIO peripheral clock
   LPC_CCU1->CLK_M4_GPIO_CFG |= CCU1_CLK_M4_GPIO_CFG_RUN_Msk;
   while(!(LPC_CCU1->CLK_M4_GPIO_STAT & CCU1_CLK_M4_GPIO_STAT_RUN_Msk));
   Board_GPIO_Init();
}


#define APP_NTP_SERVER_NAME "time.google.com"
#define APP_NTP_IP "216.239.35.4"

error_t sntpGetTime(char *ntp_server)
{
   error_t error;
   uint32_t kissCode;
   time_t unixTime;
   DateTime date;
   IpAddr ipAddr;
   NtpTimestamp timestamp;
#if 1
   uint64_t fraction;
   int msec;
#endif   

   //Initialize SNTP client context
   sntpClientInit(&sntpClientContext);

   //Start of exception handling block
   do
   {
      //Debug message
      TRACE_INFO("\r\n\r\nResolving server name(%s)...\r\n", ntp_server);

      //Resolve NTP server name
      error = getHostByName(NULL, ntp_server, &ipAddr, 0);
      //Any error to report?
      if(error)
      {
         //Debug message
         TRACE_INFO("Failed to resolve server name!\r\n");
         break;
      }

      //Set timeout value for blocking operations
      error = sntpClientSetTimeout(&sntpClientContext, 20000);
      //Any error to report?
      if(error)
         break;

      //Specify the IP address of the NTP server
      error = sntpClientSetServerAddr(&sntpClientContext, &ipAddr, NTP_PORT);
      //Any error to report?
      if(error)
         break;

      //Retrieve current time from NTP server
      error = sntpClientGetTimestamp(&sntpClientContext, &timestamp);

      //Check status code
      if(error == NO_ERROR)
      {
         //Unix time starts on January 1st, 1970
         unixTime = timestamp.seconds - NTP_UNIX_EPOCH;
         //Convert Unix timestamp to date
         convertUnixTimeToDate(unixTime, &date);
         //Debug message
         TRACE_INFO("UTC   date/time: %s.%03d\r\n", formatDate(&date, NULL), msec);   
//         printf("UTC   date/time: %s.%03d\r\n", formatDate(&date, NULL), msec);   
#if 1
         fraction = timestamp.fraction;
         // 밀리초 계산 (하위 32비트를 2^32로 나누고 1000을 곱함)
         msec = (uint32_t)((fraction * 1000ULL) >> 32);
			/* [26/11/20] 장치 시계는 UTC 그대로(종전: +timezone 해서 로컬 epoch). 로컬 표시는 uLocalTime */
			tickSet(unixTime, msec, 0);
			unixTime += (getTimeZone() * 60);	/* 아래 로컬 디버그 출력용 */
#endif
			//Convert Unix timestamp to date
         convertUnixTimeToDate(unixTime, &date);           
         //Debug message
         TRACE_INFO("Local date/time: %s.%03d\r\n", formatDate(&date, NULL), msec);       
      }
      else if(error == ERROR_REQUEST_REJECTED)
      {
         //Retrieve kiss code
         kissCode = sntpClientGetKissCode(&sntpClientContext);
         // printf("UTC   ERROR_REQUEST_REJECTED: kissCode  '%c%c%c%c'\r\n", (kissCode >> 24) & 0xFF,
         //    (kissCode >> 16) & 0xFF, (kissCode >> 8) & 0xFF, kissCode & 0xFF);

         //Debug message
         TRACE_INFO("Kiss code: '%c%c%c%c'\r\n", (kissCode >> 24) & 0xFF,
            (kissCode >> 16) & 0xFF, (kissCode >> 8) & 0xFF, kissCode & 0xFF);
      }
      else
      {
         //Debug message
         TRACE_INFO("Failed to retrieve NTP timestamp!\r\n");
//         printf("[%d]Failed to retrieve NTP timestamp!\r\n", error);   
      }

      //End of exception handling block
   } while(0);

   //Release SNTP client context
   sntpClientDeinit(&sntpClientContext);

   //Return status code
   return error;
}

void sntpTask(void *arg)
{
   char_t buffer[40];
#if (IPV4_SUPPORT == ENABLED)
   Ipv4Addr ipv4Addr;
#endif
   int interval = 0, errcnt=0;
   error_t error;
	uint16_t ntpInterval = getNtpInterval();

   //Point to the network interface
   NetInterface *interface = &netInterface[0];

   printf("sntpTask interval = %d\n", ntpInterval);
   
   osDelayTask(10000);
   interval = 60;
//   ntpInterval = 1;
   //Endless loop
   while(1)
   {
#if (IPV4_SUPPORT == ENABLED)
      ipv4GetHostAddr(interface, &ipv4Addr);
//      printf("IPv4 Addr : %-16s\r\n", ipv4AddrToString(ipv4Addr, buffer));
#endif
      if (++interval >= ntpInterval) {
         interval = 0;
         /* 서버 = IP 또는 도메인(comm.sntpServer) — sntpGetTime이 getHostByName으로 해석 */
         strncpy(buffer, getNtpServer(), sizeof(buffer) - 1);
         buffer[sizeof(buffer) - 1] = '\0';
         error = sntpGetTime(buffer);
         if (error == NO_ERROR) {
            Sntp_Set(0);
            errcnt = 0;            
//            interval = 0;
         }
         else {
            if(++errcnt > 5)
               Sntp_Set(1);
               
            osDelayTask(1000);
            continue;
         }
      }               
      osDelayTask(60000);   
//      osDelayTask(10000);   
   }   
}

int   getRstpState(int port)
{
   error_t error;
   StpPortState     sts;

   error = rstpGetPortState(&rstpBridgeContext, port, &sts);
   //printf("getRstpState[%d] = %d, %d\n", port, sts, error);
   return sts;
}

void dhcpClientStateChangeCallback(DhcpClientContext *context,
   NetInterface *interface, DhcpState state) 
{
	if (state == DHCP_STATE_BOUND) {
		Ipv4Addr ipAddr;
		char ipStr[16];

		ipv4GetHostAddr(interface, &ipAddr);
		ipv4AddrToString(ipAddr, ipStr);
		printf("💡 DHCP IP Assigned: %s\n", ipStr);
		
		//memcpy(&dhcpIpAddr, &ipAddr, sizeof(dhcpIpAddr));
		setMeterIpAddr(ipAddr);

		/* DHCP 주소를 받았으면 AutoIP 주소는 내려놓는다(RFC 3927 §1.9). 갱신(renew) 때는 할 일 없음 */
		if (autoIpContext.running ||
			interface->ipv4Context.addrList[APP_AUTOIP_ADDR_INDEX].state != IPV4_ADDR_STATE_INVALID) {
			autoIpStop(&autoIpContext);
			osAcquireMutex(&netMutex);
			autoIpResetConfig(&autoIpContext);
			mdnsResponderStartProbing(interface->mdnsResponderContext);	/* A 레코드에서 169.254 제거 */
			osReleaseMutex(&netMutex);
			printf("AutoIP stopped (DHCP bound)\n");
		}
	}
}

/* DHCP 시간 초과(PC 1:1·데이지체인 설치 등 DHCP 서버 없음) → AutoIP 시작.
 * 링크가 다시 올라오면 DHCP 가 INIT 부터 다시 시작하므로 이 콜백도 다시 불린다 */
static void dhcpClientTimeoutCallback(DhcpClientContext *context, NetInterface *interface)
{
	if (!autoIpContext.running) {
		printf("DHCP timeout -> AutoIP start\n");
		autoIpStart(&autoIpContext);
	}
}

static void autoIpStateChangeCallback(AutoIpContext *context, NetInterface *interface, AutoIpState state)
{
	if (state == AUTO_IP_STATE_CONFIGURED && dhcpClientContext.state != DHCP_STATE_BOUND) {
		char ipStr[16];
		ipv4AddrToString(context->linkLocalAddr, ipStr);
		printf("AutoIP Assigned: %s\n", ipStr);
		setMeterIpAddr(context->linkLocalAddr);	/* IpScan 응답 주소 */
	}
}

void init(void) 
{
   error_t error;
   uint_t i;
   OsTaskId taskId;
   OsTaskParameters taskParams;
   NetInterface *interface;
   MacAddr macAddr;
   Ipv4Addr ipv4Addr;
   Ipv6Addr ipv6Addr;
   char macstr[32];
   char hostName[NET_MAX_HOSTNAME_LEN + 1];

   db_init();


   //SNMPv2-MIB initialization
   error = snmpMibInit();
   //Any error to report?
   if(error)
   {
      //Debug message
      TRACE_ERROR("Failed to initialize SNMPv2-MIB!\r\n");
   }

   /* system 그룹 — 데모 기본값("Description"/"Name"...) 대신 실제 장치 정보.
    * sysContact/sysLocation은 통신 설정(comm.snmpContact/Location, Modbus 7316~7347). 미설정 시 빈 문자열(RFC 3418).
    * sysObjectID(1.3.6.1.4.1.67140.1)는 SNMP 기동 시 snmpTrapInit()에서 설정(PEN 정의 일원화). */
   snmpCfgLoad();
   webGetSysDescr(snmpMibBase.sysGroup.sysDescr, sizeof(snmpMibBase.sysGroup.sysDescr));
   snmpMibBase.sysGroup.sysDescrLen = osStrlen(snmpMibBase.sysGroup.sysDescr);
   webGetHostname(snmpMibBase.sysGroup.sysName, sizeof(snmpMibBase.sysGroup.sysName));
   snmpMibBase.sysGroup.sysNameLen = osStrlen(snmpMibBase.sysGroup.sysName);
   osStrncpy(snmpMibBase.sysGroup.sysContact, snmpCfgActive()->contact,
      sizeof(snmpMibBase.sysGroup.sysContact));
   snmpMibBase.sysGroup.sysContactLen = osStrlen(snmpCfgActive()->contact);
   osStrncpy(snmpMibBase.sysGroup.sysLocation, snmpCfgActive()->location,
      sizeof(snmpMibBase.sysGroup.sysLocation));
   snmpMibBase.sysGroup.sysLocationLen = osStrlen(snmpCfgActive()->location);

   //BRIDGE-MIB initialization
   error = bridgeMibInit();
   //Any error to report?
   if(error)
   {
      //Debug message
      TRACE_ERROR("Failed to initialize BRIDGE-MIB!\r\n");
   }

   //RSTP-MIB initialization
   error = rstpMibInit();
   //Any error to report?
   if(error)
   {
      //Debug message
      TRACE_ERROR("Failed to initialize RSTP-MIB!\r\n");
   }

   //TCP/IP stack initialization
   error = netInit();
   //Any error to report?
   if(error)
   {
      //Debug message
      TRACE_ERROR("Failed to initialize TCP/IP stack!\r\n");
   }

   //Configure the first Ethernet interface
   interface = &netInterface[0];

   //Set interface name
   netSetInterfaceName(interface, APP_IF_NAME);
   //Set host name — mDNS와 동일한 "sv300-<SN>" (LLMNR·DHCP 호스트명)
   webGetHostname(hostName, sizeof(hostName));
   netSetHostname(interface, hostName);
   //Set host MAC address
   macAddrGetStr(macstr);
   macStringToAddr(macstr, &macAddr);
   netSetMacAddr(interface, &macAddr);
   //Select the relevant MAC driver
   netSetDriver(interface, &lpc43xxEthDriver);
   
#if defined(USE_KSZ8863)
   //Select the relevant switch driver
   netSetSwitchDriver(interface, &ksz8863SwitchDriver);
#if 1
   //Underlying SPI driver
   netSetSmiDriver(interface, &smiDriver);
#else   
   //Underlying SPI driver
   netSetSpiDriver(interface, &spiDriver);
#endif   
#elif defined(USE_LAN9303)
   //Select the relevant switch driver
   netSetSwitchDriver(interface, &lan9303SwitchDriver);
#endif

   //Initialize network interface
   error = netConfigInterface(interface);
   //Any error to report?
   if(error)
   {
      //Debug message
      TRACE_ERROR("Failed to configure interface %s!\r\n", interface->name);
   }

   //Get default settings
   rstpGetDefaultSettings(&rstpBridgeSettings);
   //Underlying network interface
   rstpBridgeSettings.interface = interface;
   //Bridge ports
   rstpBridgeSettings.numPorts = RSTP_BRIDGE_NUM_PORTS;
   rstpBridgeSettings.ports = rstpBridgePorts;

   //RSTP bridge initialization
   error = rstpInit(&rstpBridgeContext, &rstpBridgeSettings);
   //Failed to initialize RSTP bridge?
   if(error)
   {
      //Debug message
      TRACE_ERROR("Failed to initialize RSTP bridge!\r\n");
   }

   //Configure bridge ports
   for(i = 1; i <= rstpBridgeContext.numPorts; i++)
   {
      rstpSetAdminPointToPointMac(&rstpBridgeContext, i, RSTP_ADMIN_P2P_MAC_FORCE_TRUE);
      rstpSetAutoEdgePort(&rstpBridgeContext, i, TRUE);
      rstpSetAdminPortState(&rstpBridgeContext, i, TRUE);
   }

   //Start RSTP bridge
   error = rstpStart(&rstpBridgeContext);
   //Failed to start RSTP bridge?
   if(error)
   {
      //Debug message
      TRACE_ERROR("Failed to start RSTP bridge!\r\n");
   }

   //Attach the RSTP bridge context to the BRIDGE-MIB and RSTP-MIB
   bridgeMibSetRstpBridgeContext(&rstpBridgeContext);
   rstpMibSetRstpBridgeContext(&rstpBridgeContext);

   if (dhcpModeGet()) {
      //Get default settings
      dhcpClientGetDefaultSettings(&dhcpClientSettings);
      //Set the network interface to be configured by DHCP
      dhcpClientSettings.interface = interface;
      //Disable rapid commit option
      dhcpClientSettings.rapidCommit = FALSE;

		// 2025-3-24, dhcpStateChange CallBack
		dhcpClientSettings.stateChangeEvent = dhcpClientStateChangeCallback;
		// 2026-11-17, DHCP 응답 없으면 AutoIP — 납품 기본 DHCP 상태로 PC 1:1·데이지체인 첫 접속
		dhcpClientSettings.timeout = APP_DHCP_AUTOIP_TIMEOUT;
		dhcpClientSettings.timeoutEvent = dhcpClientTimeoutCallback;

		autoIpGetDefaultSettings(&autoIpSettings);
		autoIpSettings.interface = interface;
		autoIpSettings.ipAddrIndex = APP_AUTOIP_ADDR_INDEX;
		autoIpSettings.stateChangeEvent = autoIpStateChangeCallback;
		error = autoIpInit(&autoIpContext, &autoIpSettings);
		if (error)
			TRACE_ERROR("Failed to initialize Auto-IP!\r\n");

      //DHCP client initialization
      error = dhcpClientInit(&dhcpClientContext, &dhcpClientSettings);
      //Failed to initialize DHCP client?
      if(error)
      {
         //Debug message
         TRACE_ERROR("Failed to initialize DHCP client!\r\n");
      }

      //Start DHCP client
      error = dhcpClientStart(&dhcpClientContext);
      //Failed to start DHCP client?
      if(error)
      {
         //Debug message
         TRACE_ERROR("Failed to start DHCP client!\r\n");
      }
   }
   else {
      char ipstr[32];
      
      //Set IPv4 host address
      ipAddrGet(ipstr);
      ipv4StringToAddr(ipstr, &ipv4Addr);
      ipv4SetHostAddr(interface, ipv4Addr);
		setMeterIpAddr(ipv4Addr);
		
      //Set subnet mask
      subnetMaskGet(ipstr);
      ipv4StringToAddr(ipstr, &ipv4Addr);
      ipv4SetSubnetMask(interface, ipv4Addr);

      //Set default gateway
      gatewayIpGet(ipstr);
      ipv4StringToAddr(ipstr, &ipv4Addr);
      ipv4SetDefaultGateway(interface, ipv4Addr);

      //Set primary and secondary DNS servers
      priDnsIpGet(ipstr);
      ipv4StringToAddr(ipstr, &ipv4Addr);
      ipv4SetDnsServer(interface, 0, ipv4Addr);
      secDnsIpGet(ipstr);
      ipv4StringToAddr(ipstr, &ipv4Addr);
      ipv4SetDnsServer(interface, 1, ipv4Addr);
   }

#if (IPV6_SUPPORT == ENABLED)
#if (APP_USE_SLAAC == ENABLED)
   //Get default settings
   slaacGetDefaultSettings(&slaacSettings);
   //Set the network interface to be configured
   slaacSettings.interface = interface;

   //SLAAC initialization
   error = slaacInit(&slaacContext, &slaacSettings);
   //Failed to initialize SLAAC?
   if(error)
   {
      //Debug message
      TRACE_ERROR("Failed to initialize SLAAC!\r\n");
   }

   //Start IPv6 address autoconfiguration process
   error = slaacStart(&slaacContext);
   //Failed to start SLAAC process?
   if(error)
   {
      //Debug message
      TRACE_ERROR("Failed to start SLAAC!\r\n");
   }
#else
   //Set link-local address
   ipv6StringToAddr(APP_IPV6_LINK_LOCAL_ADDR, &ipv6Addr);
   ipv6SetLinkLocalAddr(interface, &ipv6Addr);

   //Set IPv6 prefix
   ipv6StringToAddr(APP_IPV6_PREFIX, &ipv6Addr);
   ipv6SetPrefix(interface, 0, &ipv6Addr, APP_IPV6_PREFIX_LENGTH);

   //Set global address
   ipv6StringToAddr(APP_IPV6_GLOBAL_ADDR, &ipv6Addr);
   ipv6SetGlobalAddr(interface, 0, &ipv6Addr);

   //Set default router
   ipv6StringToAddr(APP_IPV6_ROUTER, &ipv6Addr);
   ipv6SetDefaultRouter(interface, 0, &ipv6Addr);

   //Set primary and secondary DNS servers
   ipv6StringToAddr(APP_IPV6_PRIMARY_DNS, &ipv6Addr);
   ipv6SetDnsServer(interface, 0, &ipv6Addr);
   ipv6StringToAddr(APP_IPV6_SECONDARY_DNS, &ipv6Addr);
   ipv6SetDnsServer(interface, 1, &ipv6Addr);
#endif
#endif

   /* SNMP 사용 여부(comm.snmpEn, 7290) — 부팅 시에만 반영(변경 후 Reboot 필요).
    * OFF면 에이전트·Trap 모두 기동하지 않는다(UDP 161 닫힘). */
   if (snmpEnGet())
   {
      //Get default settings
      snmpAgentGetDefaultSettings(&snmpAgentSettings);
      //Minimum/Maximum version accepted by the SNMP agent — comm.snmpVer(7291)
      snmpAgentSettings.versionMin = SNMP_VERSION_1;
      snmpAgentSettings.versionMax = SNMP_VERSION_2C;
#if (SNMP_V3_SUPPORT == ENABLED)
      if (snmpVerGet() == 1)          /* v1/v2c/v3 */
         snmpAgentSettings.versionMax = SNMP_VERSION_3;
      else if (snmpVerGet() == 2)     /* v3 only */
         snmpAgentSettings.versionMin = snmpAgentSettings.versionMax = SNMP_VERSION_3;
#else
      if (snmpVerGet() != 0)
         printf("[SNMP] v3 not supported in this FW — v1/v2c (snmpVer=%d)\n", snmpVerGet());
#endif
      //SNMP port number
      snmpAgentSettings.port = SNMP_PORT;
      //SNMP trap port number
      snmpAgentSettings.trapPort = SNMP_TRAP_PORT;
      //Random data generation (SNMPv3 USM)
      snmpAgentSettings.randCallback = snmpRandCallback;

      //SNMP agent initialization
      error = snmpAgentInit(&snmpAgentContext, &snmpAgentSettings);
      //Failed to initialize SNMP agent?
      if(error)
      {
         //Debug message
         TRACE_ERROR("Failed to initialize SNMP agent!\r\n");
      }

#if (SNMP_V3_SUPPORT == ENABLED)
      /* SNMPv3 — 순서 중요: engineBoots → engineID → USM 사용자(키를 engineID로 지역화).
       * v1/v2c만 허용(snmpVer=0)이어도 engineID·boots는 설정해 둔다(무해) */
      snmpAgentSetEngineBoots(&snmpAgentContext, (int32_t)snmpCfgNextBoots());
      snmpSetEngineId(&snmpAgentContext, interface->macAddr.b);
      if (snmpCfgActive()->v3Flags & SNMP_V3F_AUTH)
      {
         const SNMP_CFG *v3 = snmpCfgActive();
         int priv = (v3->v3Flags & SNMP_V3F_PRIV) != 0;

         //Read-only USM user — HMAC-SHA-1 또는 HMAC-SHA-256(comm 7297) (+ AES-128), raw keys (Ku)
         error = snmpAgentCreateUser(&snmpAgentContext, v3->v3User, SNMP_ACCESS_READ_ONLY,
            SNMP_KEY_FORMAT_RAW, (SnmpAuthProtocol)v3->v3AuthProto, v3->v3AuthKey,
            priv ? SNMP_PRIV_PROTOCOL_AES : SNMP_PRIV_PROTOCOL_NONE, priv ? v3->v3PrivKey : NULL);
         printf("[SNMP] v3 user '%s' %s (%s, %s, engineBoots=%u)\n", v3->v3User, error ? "FAILED" : "ok",
            v3->v3AuthProto == SNMP_AUTH_PROTOCOL_SHA256 ? "SHA-256" : "SHA-1",
            priv ? "authPriv" : "authNoPriv", (unsigned)v3->engineBoots);
      }
#endif

      //Load SNMPv2-MIB
      snmpAgentLoadMib(&snmpAgentContext, &snmpMibModule);
      //Load BRIDGE-MIB
      snmpAgentLoadMib(&snmpAgentContext, &bridgeMibModule);
      //Load RSTP-MIB
      snmpAgentLoadMib(&snmpAgentContext, &rstpMibModule);
      //SV300-MIB(Trap 알림 객체) 로드 + 알람 Trap 송신 태스크
      snmpTrapInit(&snmpAgentContext);

      //Set read-only community string — snmp.d(웹 SNMP 카드), 미설정 시 "public"
      snmpAgentCreateCommunity(&snmpAgentContext, snmpCfgActive()->community,
         SNMP_ACCESS_READ_ONLY);

      /* read-write("private") 커뮤니티는 두지 않는다 — SET 미지원(읽기전용+Trap).
       * RW 권한이 없으면 BRIDGE/RSTP-MIB도 SET이 거부되어 RO로 노출된다
       * (snmp_agent_pdu.c SET 경로의 access 검사). RSTP 동작 자체는 무관. */

      //Start SNMP agent
      error = snmpAgentStart(&snmpAgentContext);
      //Failed to start SNMP agent?
      if(error)
      {
         //Debug message
         TRACE_ERROR("Failed to start SNMP agent!\r\n");
      }
   }
   else
   {
      printf("[SNMP] disabled (snmpEn=0)\n");
   }

#if   1  // modbus
   /* Modbus TCP 사용 여부(comm.mbTcpEn, 7150) — 부팅 시에만 반영. OFF면 서버를 띄우지 않는다
    * (다시 켜려면 웹 설정 또는 콘솔 INITDB 공장초기화) */
   if (!mbTcpEnGet()) {
      printf("[MODBUS] TCP disabled (mbTcpEn=0)\n");
   }
   else {
//Get default settings
   modbusServerGetDefaultSettings(&modbusServerSettings);
   //Bind Modbus/TCP server to the desired interface
   modbusServerSettings.interface = &netInterface[0];
   //Listen to port 502
   modbusServerSettings.port = getModbusPort(); 	// APP_MODBUS_SERVER_PORT;
   //Idle connection timeout
   modbusServerSettings.timeout = APP_MODBUS_SERVER_TIMEOUT;
   //Callback functions
   modbusServerSettings.openCallback = modbusServerOpenCallback;
   modbusServerSettings.lockCallback = modbusServerLockCallback;
   modbusServerSettings.unlockCallback = modbusServerUnlockCallback;
   modbusServerSettings.readCoilCallback = modbusServerReadCoilCallback;
   modbusServerSettings.writeCoilCallback = modbusServerWriteCoilCallback;
   modbusServerSettings.readRegCallback = modbusServerReadRegCallback;
   modbusServerSettings.writeRegCallback = modbusServerWriteRegCallback;

   //Modbus/TCP server initialization
   error = modbusServerInit(&modbusServerContext, &modbusServerSettings);
   //Failed to initialize Modbus/TCP server?
   if(error)
   {
      //Debug message
      TRACE_ERROR("Failed to initialize Modbus/TCP server!\r\n");
   }

   //Start Modbus/TCP server
   error = modbusServerStart(&modbusServerContext);
   //Failed to start Modbus/TCP server?
   if(error)
   {
      //Debug message
      TRACE_ERROR("Failed to start Modbus/TCP server!\r\n");
   }
   }
#endif

   /* MQTT 계측값 전송(comm.mqttEn, 7160) — 부팅 시에만 반영. 브로커 미설정이면 기동 안 함 */
   mqttAppStart();

#ifdef _FTP_SERVER	
   //Get default settings
   ftpServerGetDefaultSettings(&ftpServerSettings);
   //Bind FTP server to the desired interface
   ftpServerSettings.interface = &netInterface[0];
   //Listen to port 21
   ftpServerSettings.port = FTP_PORT;
	ftpServerSettings.passivePortMin = 50000;  // Passive Mode 포트 범위 시작
   ftpServerSettings.passivePortMax = 50100;  // Passive Mode 포트 범위 끝
	
   //Security modes
   ftpServerSettings.mode = FTP_SERVER_MODE_PLAINTEXT;
   //Client connections
   ftpServerSettings.maxConnections = APP_FTP_MAX_CONNECTIONS;
   ftpServerSettings.connections = ftpConnections;
   //Root directory
   strcpy(ftpServerSettings.rootDir, "/");
   //TLS initialization callback function
   //ftpServerSettings.tlsInitCallback = ftpServerTlsInitCallback;
   //User verification callback function
   ftpServerSettings.checkUserCallback = ftpServerCheckUserCallback;
   //Password verification callback function
   ftpServerSettings.checkPasswordCallback = ftpServerCheckPasswordCallback;
   //Callback used to retrieve file permissions
   ftpServerSettings.getFilePermCallback = ftpServerGetFilePermCallback;

   //FTP server initialization
   error = ftpServerInit(&ftpServerContext, &ftpServerSettings);
   //Failed to initialize FTP server?
   if(error)
   {
      //Debug message
      TRACE_ERROR("Failed to initialize FTP server!\r\n");
   }

   //Start FTP server
	ftpServerContext.taskParams.priority = OS_TASK_PRIORITY_LOW;
   error = ftpServerStart(&ftpServerContext);
   //Failed to start FTP server?
   if(error)
   {
      //Debug message
      TRACE_ERROR("Failed to start FTP server!\r\n");
   }
#endif	// _FTP_SERVER

   /* mDNS 이름 광고 — 웹서버와 함께 네트워크 기동 직후에 띄운다(계측 준비 대기 없음). */
   webMdnsStart(&netInterface[0]);

   //Set task parameters
   taskParams = OS_TASK_DEFAULT_PARAMS;
   taskParams.stackSize = 200;
   taskParams.priority = OS_TASK_PRIORITY_NORMAL;

   app_init(0);   // 계측/RMSLog 등 태스크 생성(먼저)

   /* 웹 대시보드(CycloneTCP HTTP :80) — 계측 준비(g_meterReady)와 무관하게 즉시 기동한다.
    * 웹은 계측 유효성 판정이 아니라 '데이터 확인용'이므로 빨리 접속되는 편이 유리하고,
    * 계측 미준비 구간엔 0/무효값이 그대로 보인다(진단에도 그 편이 낫다).
    * Modbus(RTU·TCP)는 종전대로 Buffer Ready 후에만 응답 — modbus.c 게이트 유지. */
   webServerStart(&netInterface[0]);
   
#ifdef __FREERTOS   
   vTaskSuspend(NULL);
#else
   os_tsk_delete_self();
#endif   
}

#if 1

void proxyGetTxBuf(uint8_t *buf, int *nw);
void proxyPutRxBuf(uint8_t *buf, int  nr);
// proxy buffer
static uint8_t _buf[N_PROXY_BUF];

// buffer 부족시 nsent 는 nw 보다 적게 반환된다
int n_send(Socket *sock, uint8_t *buf, int nw) {
	size_t nsent, os = 0;
	int error;
	while (nw > 0) {
		error = socketSend(sock, &_buf[os], nw, &nsent, 0);
		if (nw != nsent) printf("--> socketSend, nw=%d, nsent=%d, e=%d\n", nw, nsent, error);
		if (error == 0 || error == ERROR_TIMEOUT) {
			if (nw != nsent) osDelayTask(5);
			nw -= nsent;
			os += nsent;
		}
		else {
			return -1;
		}
	}
	
	return nw == 0 ? 0 : -1;
}

extern void osEventFlagsSet(OsTaskId tid, int timeot);
extern void osEventFlagsWait(int flag, int timeout);

// 2025-2-26, cskang
void ProxyTask(void *arg) 
{
	error_t error;
	Socket *socket;
	Socket *clisock;
	size_t nr, nsent, nw, os;
	int	cmd;
	
	setProxyServerTid();
	
	// TCP 소켓 생성
	socket = socketOpen(SOCKET_TYPE_STREAM, SOCKET_IP_PROTO_TCP);
	if (!socket)
	{
		printf("Error on socketOpen!\n");
		osDeleteTask(OS_SELF_TASK_ID);
	}

	error = socketBind(socket, &IP_ADDR_ANY, 22);
	if (error)
	{
		printf("Error on socketBind!\n");
		socketClose(socket);
		osDeleteTask(OS_SELF_TASK_ID);;
	}

	error = socketListen(socket, 1);
	if (error ) {
		printf("Error on socketBind!\n");
		socketClose(socket);
		osDeleteTask(OS_SELF_TASK_ID);;
	}	
	
	while (1)
	{
		clisock = socketAccept(socket, NULL, NULL);
		if (!clisock)
		{
			printf("⚠️ Failed to accept connection\n");
			continue;
		}
		printf("--> accept new connection\n");
				
		socketSetTimeout(clisock, 0);  // Non-blocking
		pushSvrCmd(PROXY_ACCEPT);
		 
		while (1) {
			if (isSvrQFull() == 0) {
				
				error = socketReceive(clisock, _buf, sizeof(_buf), &nr, 0);			
				if (error == 0 || error == ERROR_TIMEOUT) {
				}
				else {
					printf("--> Client disconnected or error (%d)\n", error);
					break;				
				}
				
				if (nr > 0) {
					//printf("--> socketReceive, nr=%d\n", nr);
					pushSvrData(PROXY_S_TO_C, _buf, nr);
				}
			}

			//
			error = popCliData(&cmd, _buf, &nw);
			if (error == 0) {				
				if (cmd == PROXY_C_TO_S) {
					error = n_send(clisock, _buf, nw);
					if (error == 0) {
					}
					else {
						break;
					}
				}
				else if (cmd == PROXY_CLOSE) {
					break;
				}
			}
			
			//osDelayTask(10);
			osThreadFlagsWait(0x1, 10);
		}
		printf("close client socket ...\n");
		socketClose(clisock);
		pushSvrCmd(PROXY_CLOSE);
		
		//osDelayTask(10);
		osThreadFlagsWait(0x1, 10);
	}
}

#endif

// 2025-2-26, cskang
void IpScanListener(void *arg) 
{
	error_t error;
	Socket *socket;
	IpAddr groupAddr;
	Ipv4Addr localAddr;
	IpAddr remoteAddr;
	size_t length, nw;
	uint16_t remotePort;
	NetInterface *interface;

	// 네트워크 인터페이스 가져오기 (기본 인터페이스 사용)
	interface = netGetDefaultInterface();

	// UDP 소켓 생성
	socket = socketOpen(SOCKET_TYPE_DGRAM, SOCKET_IP_PROTO_UDP);
	if (!socket)
	{
		printf("Error on socketOpen!\n");
		osDeleteTask(OS_SELF_TASK_ID);
	}

	// 소켓을 특정 네트워크 인터페이스에 바인딩
	ipv4StringToAddr("0.0.0.0", &localAddr);
	error = socketBindToInterface(socket, interface);
	if (error)
	{
		printf("Error on socketBindToInterface!\n");
		socketClose(socket);
		osDeleteTask(OS_SELF_TASK_ID);;
	}

	// 로컬 포트 바인딩 (멀티캐스트 포트)
	error = socketBind(socket, &IP_ADDR_ANY, MULTICAST_PORT);
	if (error)
	{
		printf("Error on socketBind!\n");
		socketClose(socket);
		osDeleteTask(OS_SELF_TASK_ID);;
	}

	// 멀티캐스트 그룹 가입
	ipv4StringToAddr(MULTICAST_IP, &groupAddr.ipv4Addr);
	groupAddr.length = sizeof(Ipv4Addr);
	error = socketJoinMulticastGroup(socket, &groupAddr);
	if (error)
	{
		printf("Error on socketJoinMulticastGroup!\n");
		socketClose(socket);
		osDeleteTask(OS_SELF_TASK_ID);;
	}
	
	while (1)
	{
		// 데이터 수신
		length = sizeof(mcast_rb);
		error = socketReceiveFrom(socket, &remoteAddr, &remotePort, mcast_rb, sizeof(mcast_rb), &length, 0);
		if (!error)
		{
			mcast_rb[length] = 0;
			printf("[IpScanListener] %s:%d -> %s\n", ipAddrToString(&remoteAddr, NULL), remotePort, mcast_rb);
			
			nw = 0;
			if (strncmp((char *)mcast_rb, KEY_V0, strlen(KEY_V0)) == 0) {		
				getMeterInfoV0(mcast_tb);
				socketSendTo(socket, &groupAddr, remotePort, mcast_tb, sizeof(mcast_tb), &nw, 0);
			}
			else if (strncmp((char *)mcast_rb, KEY_V1, strlen(KEY_V1)) == 0) {
				getMeterInfoV1(mcast_tb);		
				socketSendTo(socket, &groupAddr, remotePort, mcast_tb, sizeof(mcast_tb), &nw, 0);
			}							
		}
		osDelayTask(100);
	}
}


/**
 * @brief Main entry point
 * @return Unused value
 **/

int_t main(void)
{
   //Update system core clock
   SystemCoreClockUpdate();

   //Initialize kernel
   osInitKernel();  	

/* Sets up DEBUG UART */
	Board_Debug_Init();
	rstInfoInit();		/* [26/12/14] 리셋 원인 판정(레지스터 읽기 1회) */
	{
		static const char *const rn[] = { "-", "power-on", "ext reset", "brown-out", "int wdt",
		                                  "reboot cmd", "fw update", "factory reset", "task stall" };
		const RST_INFO *ri = rstInfoGet();
		printf("[RST] cause=%s task=%u ext=0x%02x lastAlive=%u boot#%u\n",
		       rn[ri->cause < 9 ? ri->cause : 0], (unsigned)ri->task, (unsigned)ri->extStat,
		       (unsigned)ri->lastAlive, (unsigned)ri->bootCnt);
	}

   //Configure I/Os
   ioInit();
   

   //Start the execution of tasks
#ifdef __FREERTOS   
   osStartKernel();
#else
   osStartKernel(init);
#endif

   //This function should never return
   return 0;
}


/**
 * @brief TCP connection open callback function
 * @param[in] clientIpAddr IP address of the client
 * @param[in] clientPort Port number used by the client
 * @return Error code
 **/

error_t modbusServerOpenCallback(ModbusClientConnection *connection,
   IpAddr clientIpAddr, uint16_t clientPort)
{
   error_t error;

   //Set TCP keep-alive parameters
   error = socketSetKeepAliveParams(connection->socket,
      APP_MODBUS_SERVER_KEEP_ALIVE_IDLE, APP_MODBUS_SERVER_KEEP_ALIVE_INTERVAL,
      APP_MODBUS_SERVER_KEEP_ALIVE_PROBES);
   //Any error to report?
   if(error)
      return error;

   //Enable TCP keep-alive
   error = socketEnableKeepAlive(connection->socket, TRUE);
   //Any error to report?
   if(error)
      return error;

   //Successful processing
   return NO_ERROR;
}


/**
 * @brief Lock Modbus table callback function
 **/

void modbusServerLockCallback(void)
{
   /* [26/11/20] Modbus/TCP 요청 1건당 1회 호출(읽기·쓰기 모든 FC) — System Status 'Modbus RX' 카운트.
      종전엔 readMemCb 에서 워드마다 세어 웹 /api/regs 조회까지 포함됐음 */
   extern void mbRxCount(void);
   mbRxCount();
}


/**
 * @brief Unlock Modbus table callback function
 **/

void modbusServerUnlockCallback(void)
{
   /* 요청 1건 처리 끝(응답 송신 직전)마다 1회 호출 — COMM LED 반전 */
   extern void commLedPulse(void);
   commLedPulse();
}


/**
 * @brief Get coil state callback function
 * @param[in] role Client role (NULL-terminated string)
 * @param[in] address Coil address
 * @param[out] state Current coil state
 * @return Error code
 **/

error_t modbusServerReadCoilCallback(const char_t *role, uint16_t address,
   bool_t *state)
{
   error_t error;

   //Initialize status code
   error = NO_ERROR;

   //Check register address
   printf("modbusServerReadCoilCallback, address=%d\n", address);
   //Return status code
   return error;
}


/**
 * @brief Set coil state callback function
 * @param[in] role Client role (NULL-terminated string)
 * @param[in] address Address of the coil
 * @param[in] state Desired coil state
 * @param[in] commit This flag indicates the current phase (validation phase
 *   or write phase if the validation was successful)
 * @return Error code
 **/

error_t modbusServerWriteCoilCallback(const char_t *role, uint16_t address,
   bool_t state, bool_t commit)
{
   error_t error;

   //Initialize status code
   error = ERROR_INVALID_ADDRESS;

   //Return status code
   return error;
}


/**
 * @brief Get register value callback function
 * @param[in] role Client role (NULL-terminated string)
 * @param[in] address Register address
 * @param[out] state Current register value
 * @return Error code
 **/

error_t modbusServerReadRegCallback(const char_t *role, uint16_t address,
   uint16_t *value)
{
   error_t error;

   //Initialize status code
   error = NO_ERROR;
   
   //Check register address
   //printf("modbusServerReadRegCallback, address=%d\n", address);
   /* readMemCbMb = 계측 미준비(g_meterReady=0) 시 -1 → Modbus exception. 웹(web.c)은 게이트 없는
      readMemCb를 직접 쓰므로, 계측 준비 여부와 무관하게 조회 가능하다. */
   if (readMemCbMb(address, value) < 0)
      error = ERROR_INVALID_ADDRESS;

   //Return status code
   return error;
}


/**
 * @brief Set register value callback function
 * @param[in] role Client role (NULL-terminated string)
 * @param[in] address Register address
 * @param[in] state Desired register value
 * @param[in] commit This flag indicates the current phase (validation phase
 *   or write phase if the validation was successful)
 * @return Error code
 **/

error_t modbusServerWriteRegCallback(const char_t *role, uint16_t address,
   uint16_t value, bool_t commit)
{
   error_t error;

   //Initialize status code
   error = NO_ERROR;
   
	// printf("modbusServerWriteRegCallback, address=%d, value=%d, commit=%d\n",
	//    address, value, commit);

   if (commit) {
      /* 계측 미준비(g_meterReady=0)·잘못된 주소면 -1 → Modbus exception 반환(읽기와 동일) */
      if (writeMemCb(address, value) < 0)
         error = ERROR_INVALID_ADDRESS;
   }
//   //Check register address
//   if(address == 40000)
//   {
//      //Write phase?
//      if(commit)
//      {
//      }
//   }
//   else if(address == 40001)
//   {
//      //Write phase?
//      if(commit)
//      {
//      }
//   }
//   else if(address >= 40002 && address <= 40009)
//   {
//      //Writes to registers 40002 to 40009 are ignored
//   }
//   else
//   {
//      //The register address is not acceptable
//      error = ERROR_INVALID_ADDRESS;
//   }

   //Return status code
   return error;
}


#ifdef _FTP_SERVER

/**
 * @brief User verification callback function
 * @param[in] connection Handle referencing a client connection
 * @param[in] user NULL-terminated string that contains the user name
 * @return Access status (FTP_ACCESS_ALLOWED, FTP_ACCESS_DENIED or FTP_PASSWORD_REQUIRED)
 **/

uint_t ftpServerCheckUserCallback(FtpClientConnection *connection,
   const char_t *user)
{
   //Debug message
   TRACE_INFO("FTP server: User verification\r\n");

   //Manage authentication policy
   /* [26/12/02] anonymous 접속 차단 — 종전엔 비밀번호 없이 NOR 전체 읽기 + /temp 쓰기 가능했다 */
   if(!strcmp(user, "ftpuser"))
   {
      return FTP_PASSWORD_REQUIRED;
   }
   else
   {
      return FTP_ACCESS_DENIED;
   }
}


/**
 * @brief Password verification callback function
 * @param[in] connection Handle referencing a client connection
 * @param[in] user NULL-terminated string that contains the user name
 * @param[in] password NULL-terminated string that contains the corresponding password
 * @return Access status (FTP_ACCESS_ALLOWED or FTP_ACCESS_DENIED)
 **/

uint_t ftpServerCheckPasswordCallback(FtpClientConnection *connection,
   const char_t *user, const char_t *password)
{
   //Debug message
   TRACE_INFO("FTP server: Password verification\r\n");

   //Verify password
   if(!strcmp(user, "ftpuser") && !strcmp(password, "7300"))
   {
      return FTP_ACCESS_ALLOWED;
   }
   else
   {
      return FTP_ACCESS_DENIED;
   }
}


/**
 * @brief Callback used to retrieve file permissions
 * @param[in] connection Handle referencing a client connection
 * @param[in] user NULL-terminated string that contains the user name
 * @param[in] path Canonical path of the file
 * @return Permissions for the specified file
 **/

uint_t ftpServerGetFilePermCallback(FtpClientConnection *connection,
   const char_t *user, const char_t *path)
{
   uint_t perm;

   //Debug message
   TRACE_INFO("FTP server: Checking access rights for %s\r\n", path);

   //Manage access rights
   if(!strcmp(user, "ftpuser"))
   {
      //Allow read/write access
      perm = FTP_FILE_PERM_LIST | FTP_FILE_PERM_READ | FTP_FILE_PERM_WRITE;
   }
   else
   {
      //Deny access
      perm = 0;
   }

   //Return the relevant permissions
   return perm;
}

#endif	// FTPserver

#ifdef USE_FREERTOS
void vApplicationStackOverflowHook(OsTaskId xTask, char *pcTaskName) {
    // Print the name of the task that caused the stack overflow
    printf("Stack overflow in task: %s\n", pcTaskName);

    // Optionally, halt the system for debugging
    taskDISABLE_INTERRUPTS();
    for (;;);
}

void vApplicationMallocFailedHook(void) {
    // Log an error message
    printf("Malloc failed! FreeRTOS could not allocate memory.\n");

    // Disable interrupts and halt the system for debugging
    taskDISABLE_INTERRUPTS();
    for (;;);
}
#endif


