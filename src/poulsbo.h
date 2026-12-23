/*
 * Poulsbo (Intel SCH US15W, GMA500) graphics driver for Haiku - 공유 정의.
 *
 * 이 칩의 그리기 엔진은 PowerVR SGX 라 문서가 없지만, 디스플레이 파이프라인은
 * i915 계열이라 레지스터가 그대로 통한다. 이 드라이버는 그 절반만 쓴다:
 * BIOS 가 세운 모드를 그대로 두고, 하드웨어 커서를 붙인다.
 *
 * 하드웨어 커서만으로도 이 기기에서는 의미가 있다. app_server 가 소프트웨어
 * 커서를 쓰면 포인터가 움직일 때마다 그 아래를 저장·복원·합성해야 하는데,
 * 1.33 GHz Atom 과 가속 없는 프레임버퍼에서는 그 비용이 그대로 보인다.
 */
#ifndef POULSBO_H
#define POULSBO_H

#include <Accelerant.h>
#include <Drivers.h>
#include <GraphicsDefs.h>
#include <OS.h>

#define POULSBO_ACCELERANT_NAME	"poulsbo.accelerant"
#define POULSBO_PRIVATE_MAGIC	'PSBO'

#define POULSBO_CURSOR_WIDTH	64
#define POULSBO_CURSOR_HEIGHT	64
/* 커널이 만든 영역을 accelerant(유저랜드)가 clone 하려면 B_CLONEABLE_AREA 가
   있어야 한다. 없으면 clone_area 가 B_NOT_ALLOWED 로 막힌다. */
#define POULSBO_AREA_PROTECTION	(B_READ_AREA | B_WRITE_AREA \
	| B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA | B_CLONEABLE_AREA)

#define POULSBO_CURSOR_BYTES	(POULSBO_CURSOR_WIDTH * POULSBO_CURSOR_HEIGHT * 4)

typedef struct {
	uint32			magic;
	area_id			shared_area;
	area_id			registers_area;		/* BAR0, 매핑된 MMIO */
	area_id			framebuffer_area;	/* 스톨른 프레임버퍼 */
	area_id			cursor_area;		/* 물리 연속 16 KB */
	uint32			cursor_physical;	/* CURBBASE 에 그대로 쓴다 */
	uint32			framebuffer_size;
	uint32			bytes_per_row;
	uint32			framebuffer_physical;
	display_mode	current_mode;
	/* 스톨른 메모리 전체와, 프레임버퍼 뒤에 남는 자리. 남는 자리는
	   스프라이트 평면(평면 C)의 원본 버퍼로 쓴다. framebuffer_area 는
	   스톨른 전체를 덮으므로 accelerant 가 그대로 접근한다.
	   새 필드는 구조체 끝에 둔다 - 드라이버와 accelerant 의 판이 어긋나도
	   앞쪽 필드의 자리가 밀리지 않는다. 짝이 맞지 않으면 sprite_size 가
	   0 이라 오버레이 훅이 스스로 비활성이 된다. */
	uint32			stolen_size;
	uint32			sprite_offset;
	uint32			sprite_size;
	/* 오버레이 창: GTT 끝의 32 MB 를 드라이버가 맡아, 시스템 RAM 페이지를
	   묶어 오버레이 버퍼로 내준다. 디스플레이 엔진은 GTT 를 거쳐 그
	   페이지를 읽고, CPU 는 버퍼마다의 영역으로 RAM 에 바로 쓴다. 이
	   칩에서 CPU 의 애퍼처(BAR2) 접근은 GTT 를 따르지 않는다 - VAIO P 에서
	   애퍼처로 쓴 값이 그 칸의 페이지에 닿지 않았다. 크기가 0 이면
	   드라이버가 창을 열지 못한 것이고, 오버레이 훅은 스스로 비활성이
	   된다. */
	uint32			overlay_window_gtt;	/* 창 시작의 GTT 오프셋 */
	uint32			overlay_window_size;
} poulsbo_shared_info;

typedef struct {
	uint32	magic;
	area_id	shared_info_area;
} poulsbo_private_data;

/* 오버레이 버퍼 한 덩어리. offset 은 창 안의 위치(= 창 GTT 오프셋에서
   떨어진 거리), physical 은 첫 페이지의 물리 주소다 - 레지스터 이미지
   페이지는 OVADD 에 물리 주소를 쓴다. area 는 그 페이지를 담은 영역으로,
   clone 할 수 있다. 캐시를 거치는(write-back) 메모리이고 디스플레이
   엔진은 캐시를 들여다보지 않으므로, 엔진에 보이기 전에 쓴 쪽이
   clflush 로 내려야 한다. */
typedef struct {
	uint32	magic;
	uint32	size;
	uint32	offset;
	uint32	physical;
	area_id	area;
} poulsbo_overlay_memory;

enum {
	POULSBO_GET_PRIVATE_DATA = B_DEVICE_OP_CODES_END + 1,
	POULSBO_ALLOCATE_OVERLAY_MEMORY,
	POULSBO_FREE_OVERLAY_MEMORY
};

/* 디스플레이 레지스터 (파이프 B = 내장 LVDS 패널) */
#define PSB_HTOTAL_B		0x61000
#define PSB_HSYNC_B			0x61008
#define PSB_VTOTAL_B		0x6100c
#define PSB_VSYNC_B			0x61014
#define PSB_PIPEBSRC		0x6101c
#define PSB_PIPEBCONF		0x71008
#define PSB_DSPBSTRIDE		0x71188
#define PSB_DSPBSURF		0x7119c
#define PSB_CURBCNTR		0x700c0
#define PSB_CURBBASE		0x700c4
#define PSB_CURBPOS			0x700c8

/* --- 오버레이 엔진 -----------------------------------------------------
 *
 * 데이터시트(문서 319537)에는 나오지 않지만 이 칩에는 오버레이가 있다.
 * YUV 를 받아 하드웨어로 확대·축소한다. 레지스터 배치와 켜는 순서는
 * Poulsback(https://github.com/ishad0w/poulsback, MIT)의 문서와
 * poulsback_overlay_regs.c 를 따른다 - overlay_regs.c 가 그 이식이다.
 *
 *   OVADD   0x30000  레지스터 이미지 페이지의 물리 주소 | 1 을 쓰면 다음
 *                    vblank 에 0x700 바이트를 적재한다
 *   DOVSTA  0x30008  비트 31 이 서면 적재됐다
 *   OGAMC5..0 0x30010..0x30024  이미지 밖의 감마 - 선형 값을 쓴다
 *   픽셀 주소는 GTT 오프셋이다.
 *
 * 예전에 켤 때마다 화면이 죽은 것(FIFO 언더런)은 꺼진 이미지를 먼저 적재하지
 * 않고 i9xx 식 형식 값으로 바로 켰기 때문으로 보인다. DSPARB 도 오버레이에
 * 한두 캐시라인밖에 주지 않는 값이었다. EMGD 의 분할(0x1d9c)과 G_DEBUG
 * 비트 11(SGX 의 메모리 우선순위를 디스플레이 아래로)을 켤 때 함께 쓴다.
 */
#define PSB_OVADD			0x30000
#define PSB_DOVSTA			0x30008
#define PSB_OVL_LOADED		0x80000000u
#define PSB_OGAMC0			0x30024		/* OGAMC5..0 = 0x30010..0x30024 */
#define PSB_DSPARB			0x70030
#define PSB_DSPARB_EMGD		0x1d9c
#define PSB_G_DEBUG			0x20fc
#define PSB_G_DEBUG_DISPLAY_FIRST	(1u << 11)
#define PSB_PIPEBSTAT		0x71024

/* --- 스프라이트 평면 (평면 C) - 지금은 쓰지 않는다 -----------------------
 *
 * 오버레이를 찾기 전에 오버레이 훅을 이 평면으로 구현했었다. RGB 1:1 뿐이다.
 * Z 순서 비트가 0(= 디스플레이 A 위) 이어야 1 차 평면 위로 올라온다.
 */
#define PSB_DSPCCNTR		0x72180
#define PSB_DSPCLINOFF		0x72184
#define PSB_DSPCSTRIDE		0x72188
#define PSB_DSPCPOS			0x7218c
#define PSB_DSPCSIZE		0x72190
#define PSB_DSPCSURF		0x7219c
#define PSB_DSPCTILEOFF		0x721a4

#define PSB_PLANE_ENABLE			(1u << 31)
#define PSB_PLANE_FORMAT_RGB15		(0x4u << 26)
#define PSB_PLANE_FORMAT_RGB16		(0x5u << 26)
#define PSB_PLANE_FORMAT_RGB32		(0x6u << 26)
#define PSB_PLANE_SEL_PIPE_B		(1u << 24)
#define PSB_SPRITE_ABOVE_DISPLAY	0u

/* 커서 제어 비트 - 리눅스 gma500 의 gma_display.c 와 같은 조합 */
#define PSB_CURSOR_MODE_DISABLE		0x00
#define PSB_CURSOR_MODE_64_ARGB		((1 << 5) | 0x07)
/* 감마는 쓰지 않는다. 리눅스 gma500 은 이 비트를 켜지만 LUT 도 함께
   프로그래밍한다. BIOS 가 세운 모드를 그대로 쓰는 이 드라이버에서는 LUT 가
   초기화돼 있지 않아, 켜면 커서 색이 깨진다. */
#define PSB_MCURSOR_GAMMA_ENABLE	(1 << 26)
#define PSB_MCURSOR_PIPE_B			(1 << 28)
#define PSB_CURSOR_POS_SIGN			0x8000
#define PSB_CURSOR_X_SHIFT			0
#define PSB_CURSOR_Y_SHIFT			16

/* --- SGX 2D 엔진 -------------------------------------------------------
 *
 * 이 칩의 그리기 엔진은 PowerVR SGX535 다. 3D 쪽은 문서가 없지만 2D 블리터는
 * 리눅스 staging 시절의 gma500 (psb_2d.c, psb_reg.h) 에 명령 형식이 남아 있다.
 * 그 코드는 정작 `if (1 || ...) return cfb_fillrect(...)` 로 막힌 채 커밋돼서
 * 상류에서 실제로 쓰인 적은 없다.
 *
 * 리눅스와 다른 점이 하나 있고 그것이 핵심이다. psb_2d.c 는 2D 엔진의 주소
 * 기준(CR_BIF_TWOD_REQ_BASE)에 GTT 창의 주소를 넣지만, 그렇게 하면 이 기기에서
 * 아무것도 그려지지 않는다(엔진은 명령을 소비하고 완료 카운터도 올라가지만
 * 메모리는 그대로다). 프레임버퍼의 **물리 주소**를 기준으로 주면 그린다.
 */
#define PSB_SGX_OFFSET				0x40000
#define PSB_SGX_2D_SLAVE_PORT		0x4000
#define PSB_CR_BIF_TWOD_REQ_BASE	0x0c88
#define PSB_CR_2D_BLIT_STATUS		0x0e04
#define PSB_C2B_STATUS_BUSY			(1 << 24)
#define PSB_CR_2D_SOCIF				0x0e18
#define PSB_C2_SOCIF_FREESPACE_MASK	0xff

/* 명령 블록 머리 */
#define PSB_2D_SRC_OFF_BH			0x30000000
#define PSB_2D_FENCE_BH				0x70000000
#define PSB_2D_BLIT_BH				0x80000000
#define PSB_2D_SRC_SURF_BH			0x90000000
#define PSB_2D_DST_SURF_BH			0xa0000000
#define PSB_2D_FLUSH_BH				0xf0000000

#define PSB_2D_DST_8888ARGB			0x00060000
#define PSB_2D_SRC_8888ARGB			0x00060000
#define PSB_2D_USE_PAT				0x00010000
#define PSB_2D_ROP3_PATCOPY			0x0000f0f0
#define PSB_2D_ROP3_SRCCOPY			0x0000cccc
#define PSB_2D_ROP3_DSTINVERT		0x00005555
#define PSB_2D_COPYORDER_TL2BR		(0 << 23)
#define PSB_2D_COPYORDER_BR2TL		(1 << 23)
#define PSB_2D_COPYORDER_TR2BL		(2 << 23)
#define PSB_2D_COPYORDER_BL2TR		(3 << 23)
#define PSB_2D_XSTART_SHIFT			12
#define PSB_2D_XSIZE_SHIFT			12

#endif	/* POULSBO_H */
