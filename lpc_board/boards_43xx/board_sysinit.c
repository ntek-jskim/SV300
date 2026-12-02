/*
 * Copyright(C) NXP Semiconductors, 2012
 * All rights reserved.
 *
 * Software that is described herein is for illustrative purposes only
 * which provides customers with programming information regarding the
 * LPC products.  This software is supplied "AS IS" without any warranties of
 * any kind, and NXP Semiconductors and its licensor disclaim any and
 * all warranties, express or implied, including all implied warranties of
 * merchantability, fitness for a particular purpose and non-infringement of
 * intellectual property rights.  NXP Semiconductors assumes no responsibility
 * or liability for the use of the software, conveys no license or rights under any
 * patent, copyright, mask work right, or any other intellectual property rights in
 * or to any products. NXP Semiconductors reserves the right to make changes
 * in the software without notification. NXP Semiconductors also makes no
 * representation or warranty that such application will be suitable for the
 * specified use without further testing or modification.
 *
 * Permission to use, copy, modify, and distribute this software and its
 * documentation is hereby granted, under NXP Semiconductors' and its
 * licensor's relevant copyrights in the software, without fee, provided that it
 * is used in conjunction with NXP Semiconductors microcontrollers.  This
 * copyright, permission, and disclaimer notice must appear in all copies of
 * this code.
 */

#include "board.h"

/* The System initialization code is called prior to the application and
   initializes the board for run-time operation. Board initialization
   includes clock setup and default pin muxing configuration. */

/* ---------------------------------------------------------------------------
 * EMC/SDRAM 방사(EMI) 저감 설정 — 26/11/25
 *
 * [목적] 무선주파 방사시험 102MHz 대역(= 코어 204MHz ÷2 = EMC_CLK 102MHz 기본파)
 *        방사 레벨과 SDRAM 클럭 오버/언더슈트(링잉)를 SW로 낮춘다.
 *
 * [EMC_IO_SLEW] 데이터(D0~31)·어드레스(A0~14)·제어(DYCS0/WE/CAS/RAS/CKE/DQM)
 *        핀의 슬루레이트. 기본값 0(저속 slew)으로 엣지를 완만히 해 고조파·링잉을
 *        줄인다. EMC_CLK(CLK0) 자체는 셋업/홀드 마진 보존을 위해 고속 slew 유지.
 *        방사·SDRAM 동작 이상 시 SCU_MODE_HIGHSPEEDSLEW_EN 로 되돌려 재시험.
 *
 * [EMC_DISABLE_UNUSED_CLK] SDRAM 은 CLK0/DYCS0 1개만 사용(CLK1~3 기판 미연결).
 *        1 이면 NXP 권장 구성(B): CLK0·CLK2 = FUNC5(EMC_CLK01/23) 유지(CLK2 는
 *        D16~D31 읽기 기준이라 끄면 안 됨), CLK1·CLK3 = FUNC1(CLKOUT, BASE_OUT
 *        전원 꺼짐 → 정지) 로 돌려 토글 제거. 0 이면 원본 구성(A) CLK0~3 FUNC0.
 *        상세는 아래 pinclockmuxing[] 주석.
 * ------------------------------------------------------------------------- */
#ifndef EMC_IO_SLEW
#define EMC_IO_SLEW              0                            /* 0=저속(EMI↓), SCU_MODE_HIGHSPEEDSLEW_EN=고속(원복) */
#endif
#ifndef EMC_DISABLE_UNUSED_CLK
#define EMC_DISABLE_UNUSED_CLK   1                            /* 1=구성(B) CLK1·3 토글 제거, 0=구성(A) 원복 */
#endif

/*****************************************************************************
 * Private types/enumerations/variables
 ****************************************************************************/

/* Structure for initial base clock states */
struct CLK_BASE_STATES {
	CHIP_CGU_BASE_CLK_T clk;	/* Base clock */
	CHIP_CGU_CLKIN_T clkin;	/* Base clock source, see UM for allowable souorces per base clock */
	bool autoblock_enab;/* Set to true to enable autoblocking on frequency change */
	bool powerdn;		/* Set to true if the base clock is initially powered down */
};

/* Initial base clock states are mostly on */
STATIC const struct CLK_BASE_STATES InitClkStates[] = {
	{CLK_BASE_PHY_TX, CLKIN_ENET_TX, true, false},
#if defined(USE_RMII)
	{CLK_BASE_PHY_RX, CLKIN_ENET_TX, true, false},
#else
	{CLK_BASE_PHY_RX, CLKIN_ENET_RX, true, false},
#endif
	{CLK_BASE_LCD, CLKIN_MAINPLL, true, false},

	/* Clocks derived from dividers */
	{CLK_BASE_USB1, CLKIN_IDIVD, true, true}
};

#ifdef NOSDMEM
/* SPIFI: 외부 NOR — P3_3..P3_8, FUNC3 (LPC4357 UM, CH3 회로).
 * MX25L12835F는 7번핀 = RESET#(구형 MX25L1636E는 HOLD#). QE=1이면 RESET#/WP# 기능이
 * 해제되어 pin7=SIO3, pin3=SIO2로 quad 사용 가능. QE 미설정 신품은 초기 단일레인 RDID에서
 * IO3 low가 RESET#를 걸어 통신 불가(JEDEC ID=00) → SPIFI 드라이버 Init()에서 IO3를 1회
 * GPIO-high로 강제해 QE=1(비휘발성) 설정 후 IO3=SPIFI로 복귀한다. (FS_SPIFI_FlashPrg.c) */
STATIC const PINMUX_GRP_T spifipinmuxing[] = {
	{0x3, 3,  (SCU_PINIO_FAST | SCU_MODE_FUNC3)},	/* P3_3  SPIFI_SCK  */
	{0x3, 4,  (SCU_PINIO_FAST | SCU_MODE_FUNC3)},	/* P3_4  SPIFI_IO3 (신칩 RESET#, QE=1→SIO3) */
	{0x3, 5,  (SCU_PINIO_FAST | SCU_MODE_FUNC3)},	/* P3_5  SPIFI_IO2 (WP#) */
	{0x3, 6,  (SCU_PINIO_FAST | SCU_MODE_FUNC3)},	/* P3_6  SPIFI_IO1 */
	{0x3, 7,  (SCU_PINIO_FAST | SCU_MODE_FUNC3)},	/* P3_7  SPIFI_IO0 */
	{0x3, 8,  (SCU_PINIO_FAST | SCU_MODE_FUNC3)}	/* P3_8  SPIFI_CS# */
};

void Board_SPIFI_FlashPinInit(void)
{
	Chip_SCU_SetPinMuxing(spifipinmuxing, sizeof(spifipinmuxing) / sizeof(PINMUX_GRP_T));
}
#endif /* CH3 && !NOSDMEM */

STATIC const PINMUX_GRP_T pinmuxing[] = {
	/* RMII pin group */
	{0x1, 19, (SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | SCU_MODE_FUNC0)}, //ENET_REF_CLK
	{0x0,  1, (SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INACT | SCU_MODE_ZIF_DIS | SCU_MODE_FUNC6)}, //ENET_TXEN
	{0x1, 18, (SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INACT | SCU_MODE_ZIF_DIS | SCU_MODE_FUNC3)}, //ENET_TXD0
	{0x1, 20, (SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INACT | SCU_MODE_ZIF_DIS | SCU_MODE_FUNC3)}, //ENET_TXD1
	{0x1, 17, (SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | SCU_MODE_FUNC3)}, //ENET_MDIO
	{0xC,  1, (SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INACT | SCU_MODE_ZIF_DIS | SCU_MODE_FUNC3)}, //ENET_MDC
	{0x1, 16, (SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | SCU_MODE_FUNC7)}, //ENET_RX_DV
	{0x1, 15, (SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | SCU_MODE_FUNC3)}, //ENET_RXD0
	{0x0,  0, (SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | SCU_MODE_FUNC2)}, //ENET_RXD1

	/* External data lines D0 .. D31  (EMC_IO_SLEW: EMI 저감 저속 slew) */
	// D[0..7]
	{0x1,  7, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | EMC_IO_SLEW | SCU_MODE_FUNC3)},
	{0x1,  8, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | EMC_IO_SLEW | SCU_MODE_FUNC3)},
	{0x1,  9, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | EMC_IO_SLEW | SCU_MODE_FUNC3)},
	{0x1, 10, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | EMC_IO_SLEW | SCU_MODE_FUNC3)},
	{0x1, 11, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | EMC_IO_SLEW | SCU_MODE_FUNC3)},
	{0x1, 12, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | EMC_IO_SLEW | SCU_MODE_FUNC3)},
	{0x1, 13, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | EMC_IO_SLEW | SCU_MODE_FUNC3)},
	{0x1, 14, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | EMC_IO_SLEW | SCU_MODE_FUNC3)},
	// D[8..15]
	{0x5,  4, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | EMC_IO_SLEW | SCU_MODE_FUNC2)},
	{0x5,  5, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | EMC_IO_SLEW | SCU_MODE_FUNC2)},
	{0x5,  6, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | EMC_IO_SLEW | SCU_MODE_FUNC2)},
	{0x5,  7, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | EMC_IO_SLEW | SCU_MODE_FUNC2)},
	{0x5,  0, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | EMC_IO_SLEW | SCU_MODE_FUNC2)},
	{0x5,  1, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | EMC_IO_SLEW | SCU_MODE_FUNC2)},
	{0x5,  2, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | EMC_IO_SLEW | SCU_MODE_FUNC2)},
	{0x5,  3, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | EMC_IO_SLEW | SCU_MODE_FUNC2)},
	// D[16..23]
	{0xD,  2, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | EMC_IO_SLEW | SCU_MODE_FUNC2)},
	{0xD,  3, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | EMC_IO_SLEW | SCU_MODE_FUNC2)},
	{0xD,  4, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | EMC_IO_SLEW | SCU_MODE_FUNC2)},
	{0xD,  5, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | EMC_IO_SLEW | SCU_MODE_FUNC2)},
	{0xD,  6, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | EMC_IO_SLEW | SCU_MODE_FUNC2)},
	{0xD,  7, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | EMC_IO_SLEW | SCU_MODE_FUNC2)},
	{0xD,  8, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | EMC_IO_SLEW | SCU_MODE_FUNC2)},
	{0xD,  9, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | EMC_IO_SLEW | SCU_MODE_FUNC2)},
	// D[24..31]
	{0xE,  5, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | EMC_IO_SLEW | SCU_MODE_FUNC3)},
	{0xE,  6, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | EMC_IO_SLEW | SCU_MODE_FUNC3)},
	{0xE,  7, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | EMC_IO_SLEW | SCU_MODE_FUNC3)},
	{0xE,  8, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | EMC_IO_SLEW | SCU_MODE_FUNC3)},
	{0xE,  9, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | EMC_IO_SLEW | SCU_MODE_FUNC3)},
	{0xE, 10, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | EMC_IO_SLEW | SCU_MODE_FUNC3)},
	{0xE, 11, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | EMC_IO_SLEW | SCU_MODE_FUNC3)},
	{0xE, 12, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | EMC_IO_SLEW | SCU_MODE_FUNC3)},
	/* Address lines A0 .. A23  (EMC_IO_SLEW: EMI 저감 저속 slew) */
	// A[0..7]
	{0x2,  9, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | EMC_IO_SLEW | SCU_MODE_FUNC3)},
	{0x2, 10, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | EMC_IO_SLEW | SCU_MODE_FUNC3)},
	{0x2, 11, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | EMC_IO_SLEW | SCU_MODE_FUNC3)},
	{0x2, 12, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | EMC_IO_SLEW | SCU_MODE_FUNC3)},
	{0x2, 13, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | EMC_IO_SLEW | SCU_MODE_FUNC3)},
	{0x1,  0, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | EMC_IO_SLEW | SCU_MODE_FUNC2)},
	{0x1,  1, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | EMC_IO_SLEW | SCU_MODE_FUNC2)},
	{0x1,  2, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | EMC_IO_SLEW | SCU_MODE_FUNC2)},
	// A[8..14]
	{0x2,  8, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | EMC_IO_SLEW | SCU_MODE_FUNC3)},
	{0x2,  7, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | EMC_IO_SLEW | SCU_MODE_FUNC3)},
	{0x2,  6, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | EMC_IO_SLEW | SCU_MODE_FUNC2)},
	{0x2,  2, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | EMC_IO_SLEW | SCU_MODE_FUNC2)},
	{0x2,  1, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | EMC_IO_SLEW | SCU_MODE_FUNC2)},
	{0x2,  0, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | EMC_IO_SLEW | SCU_MODE_FUNC2)},
	{0x6,  8, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | EMC_IO_SLEW | SCU_MODE_FUNC1)},
//	//
//	{0x6,  7, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_FUNC1)},
//	{0xD, 16, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_FUNC2)},
//	{0xD, 15, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_FUNC2)},
//	{0xE,  0, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_FUNC3)},
//	{0xE,  1, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_FUNC3)},
//	{0xE,  2, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_FUNC3)},
//	{0xE,  3, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_FUNC3)},
//	{0xE,  4, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_FUNC3)},
//	{0xA,  4, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_FUNC3)},
	/* EMC control signals */
//	{0x1,  4, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_FUNC3)}, //BLS0
//	{0x6,  6, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_FUNC1)}, //BLS1
//	{0xD, 13, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_FUNC2)}, //BLS2
//	{0xD, 10, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_FUNC2)}, //BLS3
	{0x6,  9, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | EMC_IO_SLEW | SCU_MODE_FUNC3)}, //DYCS0
	{0x1,  6, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | EMC_IO_SLEW | SCU_MODE_FUNC3)}, //WE
	{0x6,  4, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | EMC_IO_SLEW | SCU_MODE_FUNC3)}, //CAS
	{0x6,  5, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | EMC_IO_SLEW | SCU_MODE_FUNC3)}, //RAS
	{0x6, 11, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | EMC_IO_SLEW | SCU_MODE_FUNC3)}, //CKEOUT0
	{0x6, 12, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | EMC_IO_SLEW | SCU_MODE_FUNC3)}, //DQMOUT0
	{0x6, 10, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | EMC_IO_SLEW | SCU_MODE_FUNC3)}, //DQMOUT1
	{0xD,  0, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | EMC_IO_SLEW | SCU_MODE_FUNC2)}, //DQMOUT2
	{0xE, 13, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | EMC_IO_SLEW | SCU_MODE_FUNC3)}, //DQMOUT3
//	{0x1,  3, (SCU_PINIO_FAST | SCU_MODE_FUNC3)}, //OE
//	{0x1,  5, (SCU_PINIO_FAST | SCU_MODE_FUNC3)}, //CS0
//	{0x6,  3, (SCU_PINIO_FAST | SCU_MODE_FUNC3)}, //CS1
//	{0xD, 12, (SCU_PINIO_FAST | SCU_MODE_FUNC2)}, //CS2
//	{0xD, 11, (SCU_PINIO_FAST | SCU_MODE_FUNC2)}, //CS3
//	{0x6,  1, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_FUNC1)}, //DYCS1
//	{0xD, 14, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_FUNC2)}, //DYCS2
//	{0xF, 14, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_FUNC3)}, //DYCS3
//	{0xD, 13, (SCU_PINIO_FAST | SCU_MODE_FUNC3)}, //CS3
//	{0xE, 14, (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_FUNC3)}, //DYCS3

//	/* SSP0 */
//	{0x3, 0,  (SCU_PINIO_FAST | SCU_MODE_FUNC4)},//SSP0_SCK
//	{0xF, 1,  (SCU_PINIO_FAST | SCU_MODE_FUNC2)},//SSP0_SSEL
//	{0xF, 2,  (SCU_PINIO_FAST | SCU_MODE_FUNC2)},//SSP0_MISO
//	{0xF, 3,  (SCU_PINIO_FAST | SCU_MODE_FUNC2)},//SSP0_MOSI

	/* LCD interface */
#if 0	
	// RED
	{0x4,  2, ( SCU_MODE_INACT | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | FUNC2)}, // LCD_VD_3 @ P4.2 - RED0
	{0x8,  7, ( SCU_MODE_INACT | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | FUNC3)}, // LCD_VD_4 @ P8.7 - RED1
	{0x8,  6, ( SCU_MODE_INACT | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | FUNC3)}, // LCD_VD_5 @ P8.6 - RED2
	{0x8,  5, ( SCU_MODE_INACT | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | FUNC3)}, // LCD_VD_6 @ P8.5 - RED3
	{0x8,  4, ( SCU_MODE_INACT | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | FUNC3)}, // LCD_VD_7 @ P8.4 - RED4
	// GREEN
	{0x4, 10, ( SCU_MODE_INACT | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | FUNC2)}, // LCD_VD_10 @ P4.10 - GREEN0
	{0x4,  9, ( SCU_MODE_INACT | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | FUNC2)}, // LCD_VD_11 @ P4.9 - GREEN1
	{0x8,  3, ( SCU_MODE_INACT | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | FUNC3)}, // LCD_VD_12 @ P8.3 - GREEN2
	{0xB,  6, ( SCU_MODE_INACT | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | FUNC2)}, // LCD_VD_13 @ PB.6 - GREEN3
	{0xB,  5, ( SCU_MODE_INACT | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | FUNC2)}, // LCD_VD_14 @ PB.5 - GREEN4
	{0xB,  4, ( SCU_MODE_INACT | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | FUNC2)}, // LCD_VD_15 @ PB.4 - GREEN5
	// BLUE
	{0x7,  1, ( SCU_MODE_INACT | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | FUNC3)}, // LCD_VD_19 @ P7.1 - BLUE0
	{0xB,  3, ( SCU_MODE_INACT | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | FUNC2)}, // LCD_VD_20 @ PB.3 - BLUE1
	{0xB,  2, ( SCU_MODE_INACT | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | FUNC2)}, // LCD_VD_21 @ PB.2 - BLUE2
	{0xB,  1, ( SCU_MODE_INACT | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | FUNC2)}, // LCD_VD_22 @ PB.1 - BLUE3
	{0xB,  0, ( SCU_MODE_INACT | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | FUNC2)}, // LCD_VD_23 @ PB.0 - BLUE4
	// LCD Control
	{0x4,  5, ( SCU_MODE_INACT | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | FUNC2)}, // LCD_FP @ P4.5
	{0x4,  6, ( SCU_MODE_INACT | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | FUNC2)}, // LCD_ENAB @ P4.6
	{0x4,  7, ( SCU_MODE_INACT | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | FUNC0)}, // LCD_DCLK @ P4.7
	{0x7,  0, ( SCU_MODE_INACT | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | FUNC1)}, // LCD_LE @ P7.0 (PWM)
	{0x7,  6, ( SCU_MODE_INACT | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | FUNC3)}, // LCD_LP @ P7.6
	{0x7,  7, ( SCU_MODE_INACT | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | FUNC3)}, // LCD_PWR @ P7.7
//	{0xF,  4, ( SCU_MODE_INACT | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | FUNC1)}, // LCD_CLKIN @ PF.4
#else
	// RED[0..7]
	{0x4,  1, ( SCU_MODE_INACT | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | FUNC2)}, 
	{0x4,  4, ( SCU_MODE_INACT | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | FUNC2)}, 
	{0x4,  3, ( SCU_MODE_INACT | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | FUNC2)}, 
	{0x4,  2, ( SCU_MODE_INACT | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | FUNC2)}, 
	{0x8,  7, ( SCU_MODE_INACT | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | FUNC3)}, 
	{0x8,  6, ( SCU_MODE_INACT | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | FUNC3)}, 
	{0x8,  5, ( SCU_MODE_INACT | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | FUNC3)}, 
	{0x8,  4, ( SCU_MODE_INACT | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | FUNC3)}, 
	// GREEN[0..7]
	{0x7,  5, ( SCU_MODE_INACT | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | FUNC3)}, 
	{0x4,  8, ( SCU_MODE_INACT | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | FUNC2)}, 
	{0x4, 10, ( SCU_MODE_INACT | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | FUNC2)}, 
	{0x4,  9, ( SCU_MODE_INACT | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | FUNC2)},
	{0x8,  3, ( SCU_MODE_INACT | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | FUNC3)}, 
	{0xB,  6, ( SCU_MODE_INACT | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | FUNC2)}, 
	{0xB,  5, ( SCU_MODE_INACT | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | FUNC2)}, 
	{0xB,  4, ( SCU_MODE_INACT | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | FUNC2)}, 
	// BLUE[0..7]
	{0x7,  4, ( SCU_MODE_INACT | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | FUNC3)}, 
	{0x7,  3, ( SCU_MODE_INACT | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | FUNC3)}, 
	{0x7,  2, ( SCU_MODE_INACT | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | FUNC3)}, 
	{0x7,  1, ( SCU_MODE_INACT | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | FUNC3)}, 
	{0xB,  3, ( SCU_MODE_INACT | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | FUNC2)}, 
	{0xB,  2, ( SCU_MODE_INACT | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | FUNC2)}, 
	{0xB,  1, ( SCU_MODE_INACT | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | FUNC2)}, 
	{0xB,  0, ( SCU_MODE_INACT | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | FUNC2)},
	//
	{0x4,  5, ( SCU_MODE_INACT | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | FUNC2)}, // LCD_FP @ P4.5
	{0x4,  6, ( SCU_MODE_INACT | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | FUNC2)}, // LCD_ENAB @ P4.6
	{0x4,  7, ( SCU_MODE_INACT | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | FUNC0)}, // LCD_DCLK @ P4.7
	{0x7,  0, ( SCU_MODE_INACT | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | FUNC1)}, // LCD_LE @ P7.0
	{0x7,  6, ( SCU_MODE_INACT | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | FUNC3)}, // LCD_LP @ P7.6
	{0x7,  7, ( SCU_MODE_INACT | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | FUNC3)}, 	
#endif
	
//	/*  I2S  */
//	{0x3,  0,  (SCU_PINIO_FAST | SCU_MODE_FUNC2)}, //I2S0_TX_CLK
//	{0xC, 12,  (SCU_PINIO_FAST | SCU_MODE_FUNC6)}, //I2S0_TX_SDA
//	{0xC, 13,  (SCU_PINIO_FAST | SCU_MODE_FUNC6)}, //I2S0_TX_WS
//	{0x6,  0,  (SCU_PINIO_FAST | SCU_MODE_FUNC4)}, //I2S0_RX_SCK
//	{0x6,  1,  (SCU_PINIO_FAST | SCU_MODE_FUNC3)}, //I2S0_RX_WS
//	{0x6,  2,  (SCU_PINIO_FAST | SCU_MODE_FUNC3)}, //I2S0_RX_SDA

//	/*  CCAN  */
//	{0x3, 1,    (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_FUNC2)}, // P3.1 CAN0 RD
//	{0x3, 2,    (SCU_MODE_INACT | SCU_MODE_FUNC2)},	                     // P3.2 CAN0 TD */
};

/* Pin clock mux values, re-used structure, value in first index is meaningless.
 * 첫 인덱스(pinnum)는 SFSCLK[0..3] = CLK0~CLK3 번호로 쓰인다.
 *
 * ★CLK0·CLK2 는 끄면 안 됨 — 기판에 신호를 내보내려는 게 아니라, 칩이 SDRAM 읽기
 *   시점을 잡는 기준(read data capture feedback clock)으로 쓰기 때문. 32비트 버스
 *   (EMC_DYN_CONFIG_DATA_BUS_32)에서 바이트 묶음별로 나뉜다:
 *     CLK0(EMC_CLK01) → D0~D15 읽기 기준 + SDRAM 클럭 구동
 *     CLK2(EMC_CLK23) → D16~D31 읽기 기준 (기판 연결은 없어도 내부 캡처에 필요)
 *   CLK2 를 끄면 상위 16비트 읽기 기준이 사라져 read 오류가 날 수 있다.
 *
 * NXP 답변: 허용 구성은 두 가지뿐 —
 *   (A) CLK0~3 네 핀 모두 FUNC0(EMC_CLK), 또는
 *   (B) CLK0·CLK2 를 FUNC5 의 '합친 클럭'(EMC_CLK01/EMC_CLK23)으로 두고
 *       CLK1·CLK3 을 EMC 클럭이 아닌 용도로 돌림.
 *   FUNC5 핀이 SDRAM 클럭을 겸해 구동해도 무방(포럼에 CLK2=EMC_CLK23 을 SDRAM 에
 *   직접 연결한 보드도 NXP 가 문제없다고 답변; 당사는 같은 일을 CLK0 으로 함).
 *
 * EMC_DISABLE_UNUSED_CLK=1 → 구성 (B):
 *   CLK0·CLK2 = FUNC5(EMC_CLK01/23) 활성, 고속 slew 유지(셋업/홀드 마진 보존).
 *   CLK1·CLK3 = FUNC1(CLKOUT)+pull-down, EMC 클럭에서 떼어 토글 제거(방사원 축소).
 * EMC_DISABLE_UNUSED_CLK=0 → 구성 (A): 원본대로 CLK0~3 전부 FUNC0. */
STATIC const PINMUX_GRP_T pinclockmuxing[] = {
#if EMC_DISABLE_UNUSED_CLK
	{0, 0,  (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_FUNC5)},   /* CLK0=EMC_CLK01: D0~D15 capture + SDRAM clk */
	{0, 1,  (SCU_MODE_PULLDOWN | SCU_MODE_FUNC1)},                                                                   /* CLK1 미사용 → CLKOUT+pull-down(출력 끔) */
	{0, 2,  (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_FUNC5)},   /* CLK2=EMC_CLK23: D16~D31 capture */
	{0, 3,  (SCU_MODE_PULLDOWN | SCU_MODE_FUNC1)},                                                                   /* CLK3 미사용 → CLKOUT+pull-down(출력 끔) */
#else
	{0, 0,  (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_FUNC0)},
	{0, 1,  (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_FUNC0)},
	{0, 2,  (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_FUNC0)},
	{0, 3,  (SCU_MODE_INACT | SCU_MODE_INBUFF_EN | SCU_MODE_ZIF_DIS | SCU_MODE_HIGHSPEEDSLEW_EN | SCU_MODE_FUNC0)},
#endif
};

/* EMC clock delay */
#define CLK0_DELAY 5

/* EA SDRAM timing and chip config */
STATIC const IP_EMC_DYN_CONFIG_T IS42S32800D_config = {
  EMC_NANOSECOND(64000000 / 4096), /* Row refresh time */
  0x01,                            /* Command Delayed */
  EMC_NANOSECOND(20),
  EMC_NANOSECOND(45),
  EMC_NANOSECOND(70),
  EMC_CLOCK(0x05),
  EMC_CLOCK(0x05),
  EMC_NANOSECOND(14),
  EMC_NANOSECOND(68),
  EMC_NANOSECOND(68),
  EMC_NANOSECOND(70),
  EMC_NANOSECOND(14),
  EMC_CLOCK(0x02),
  {
    {
      EMC_ADDRESS_DYCS0, /* EA Board uses DYCS0 for SDRAM */
      3,                 /* RAS */

      EMC_DYN_MODE_WBMODE_PROGRAMMED |
      EMC_DYN_MODE_OPMODE_STANDARD |
      EMC_DYN_MODE_CAS_3 |
      EMC_DYN_MODE_BURST_TYPE_SEQUENTIAL |
      EMC_DYN_MODE_BURST_LEN_4,

      EMC_DYN_CONFIG_DATA_BUS_32 |
      EMC_DYN_CONFIG_8Mx16_4BANKS_12ROWS_9COLS
    },
    {0, 0, 0, 0},
    {0, 0, 0, 0},
    {0, 0, 0, 0}
  }
};

/* NorFlash timing and chip Config */
STATIC const IP_EMC_STATIC_CONFIG_T SST39VF320_config = {
	0,
	EMC_STATIC_CONFIG_MEM_WIDTH_16 |
	EMC_STATIC_CONFIG_CS_POL_ACTIVE_LOW |
	EMC_STATIC_CONFIG_BLS_HIGH,

	EMC_NANOSECOND(0),
	EMC_NANOSECOND(35),
	EMC_NANOSECOND(70),
	EMC_NANOSECOND(70),
	EMC_NANOSECOND(40),
	EMC_CLOCK(4)
};

/* NandFlash timing and chip Config */
STATIC const IP_EMC_STATIC_CONFIG_T K9F1G_config = {
	1,
	EMC_STATIC_CONFIG_MEM_WIDTH_8 |
	EMC_STATIC_CONFIG_CS_POL_ACTIVE_LOW |
	EMC_STATIC_CONFIG_BLS_HIGH,

	EMC_NANOSECOND(0),
	EMC_NANOSECOND(35),
	EMC_NANOSECOND(70),
	EMC_NANOSECOND(70),
	EMC_NANOSECOND(40),
	EMC_CLOCK(4)
};

/*
 * Configuration for the memory mapped LEDs on the OEM Base Board
 */
STATIC const IP_EMC_STATIC_CONFIG_T memreg_config = {
	2,
	EMC_STATIC_CONFIG_MEM_WIDTH_16,

	EMC_NANOSECOND(0),
	EMC_NANOSECOND(0),
	EMC_NANOSECOND(0),
	EMC_NANOSECOND(0),
	EMC_NANOSECOND(0),
	EMC_CLOCK(4)
};

/*****************************************************************************
 * Public types/enumerations/variables
 ****************************************************************************/

/*****************************************************************************
 * Private functions
 ****************************************************************************/

/*****************************************************************************
 * Public functions
 ****************************************************************************/

/* Sets up system pin muxing */
void Board_SetupMuxing(void)
{
	int i;
	/* Setup system level pin muxing */
	Chip_SCU_SetPinMuxing(pinmuxing, sizeof(pinmuxing) / sizeof(PINMUX_GRP_T));

	/* Clock pins only, group field not used */
	for (i = 0; i < (sizeof(pinclockmuxing) / sizeof(pinclockmuxing[0])); i++) {
		Chip_SCU_ClockPinMuxSet(pinclockmuxing[i].pinnum, pinclockmuxing[i].modefunc);
	}
#ifdef NOSDMEM
	/* SPIFI 외부 Flash 핀 (CH3 회로에서만 사용) */
	Board_SPIFI_FlashPinInit();
#endif

	{
		int j;
		int num = sizeof(pinmuxing) / sizeof(PINMUX_GRP_T);
		// verify that no pins are defined twice
		for (i = 0; i < num; i++) {
			for (j = i+1; j < num; j++) {
				if ((pinmuxing[i].pingrp == pinmuxing[j].pingrp) &&
					(pinmuxing[i].pinnum == pinmuxing[j].pinnum)) {
					// Found conflicting setup
					while(1) {
						num = num; /* Should handle this better, but at least it is a breakpoint */
					}
				}
			}
		}
	}
}

/* Setup external memories */
void Board_SetupExtMemory(void)
{
	/* Setup EMC Delays */
	/* Move all clock delays together */
	LPC_SCU->EMCDELAYCLK = ((CLK0_DELAY) | (CLK0_DELAY << 4) | (CLK0_DELAY << 8) | (CLK0_DELAY << 12));

	if (MAX_CLOCK_FREQ >= 120000000) {
		/* Setup EMC Clock Divider for divide by 2 - this is done in both the CCU (clocking)
		   and CREG. For frequencies over 120MHz, a divider of 2 must be used. For frequencies
		   less than 120MHz, a divider of 1 or 2 is ok. */
		Chip_Clock_EnableOpts(CLK_MX_EMC_DIV, true, true, 2);
		LPC_CREG->CREG6 |= (1 << 16);
	} else {
	    /* Setup EMC Clock Divider for divide by 1 (i.e. same as core) */
	    Chip_Clock_EnableOpts(CLK_MX_EMC_DIV, true, true, 1);
	    LPC_CREG->CREG6 &= ~(1 << 16);
	}

	/* Enable EMC clock */
	Chip_Clock_Enable(CLK_MX_EMC);

	/* Init EMC Controller -Enable-LE mode- clock ratio 1:1 */
	Chip_EMC_Init(1, 0, 0);
	/* Init EMC Dynamic Controller */
	Chip_EMC_Dynamic_Init((IP_EMC_DYN_CONFIG_T *) &IS42S32800D_config);

//	/* Init EMC Static Controller CS0 */
//	Chip_EMC_Static_Init((IP_EMC_STATIC_CONFIG_T *) &SST39VF320_config);

//	/* Init EMC Static Controller CS1 */
//	Chip_EMC_Static_Init((IP_EMC_STATIC_CONFIG_T *) &K9F1G_config);

//	/* Init Memory Controlled LEDs CS2 */
//	Chip_EMC_Static_Init((IP_EMC_STATIC_CONFIG_T *) &memreg_config);

//	/* Enable Buffer for External NOR Flash */
//	LPC_EMC->STATICCONFIG0 |= 1 << 19;
}

/* Set up and initialize clocking prior to call to main */
void Board_SetupClocking(void)
{
	int i;
	
	Chip_Clock_SetBaseClock(CLK_BASE_SPIFI, CLKIN_IRC, true, false);

	/* Setup FLASH acceleration to target clock rate prior to clock switch */
	Chip_CREG_SetFlashAcceleration(MAX_CLOCK_FREQ);

	Chip_SetupCoreClock(CLKIN_CRYSTAL, MAX_CLOCK_FREQ, true);

	/* Setup system base clocks and initial states. This won't enable and
	   disable individual clocks, but sets up the base clock sources for
	   each individual peripheral clock. */
	for (i = 0; i < (sizeof(InitClkStates) / sizeof(InitClkStates[0])); i++) {
		Chip_Clock_SetBaseClock(InitClkStates[i].clk, InitClkStates[i].clkin,
								InitClkStates[i].autoblock_enab, InitClkStates[i].powerdn);
	}

	/* Reset and enable 32Khz oscillator */
	LPC_CREG->CREG0 &= ~((1 << 3) | (1 << 2));
	LPC_CREG->CREG0 |= (1 << 1) | (1 << 0);

	/* Setup a divider E for main PLL clock switch SPIFI clock to that divider.
	   Divide rate is based on CPU speed and speed of SPI FLASH part. */
#if (MAX_CLOCK_FREQ > 180000000)
	Chip_Clock_SetDivider(CLK_IDIV_E, CLKIN_MAINPLL, 5);
#else
	Chip_Clock_SetDivider(CLK_IDIV_E, CLKIN_MAINPLL, 4);
#endif
	Chip_Clock_SetBaseClock(CLK_BASE_SPIFI, CLKIN_IDIVE, true, false);
}

void ResetPeripheral() {
	Chip_RGU_TriggerReset(RGU_LCD_RST);
	while (Chip_RGU_InReset(RGU_LCD_RST)) {
	}
	
#ifndef NOSDMEM
	Chip_RGU_TriggerReset(RGU_SDIO_RST);
	while (Chip_RGU_InReset(RGU_SDIO_RST)) {
	}
#endif
	
	Chip_RGU_TriggerReset(RGU_SSP0_RST);
	while (Chip_RGU_InReset(RGU_SSP0_RST)) {
	}
}

/* Set up and initialize hardware prior to call to main */
void Board_SystemInit(void)
{
	volatile int i;
	ResetPeripheral();
	/* Setup system clocking and memory. This is done early to allow the
	   application and tools to clear memory and use scatter loading to
	   external memory. */
	Board_SetupMuxing();
	Board_SetupClocking();
	Board_SetupExtMemory();
}


