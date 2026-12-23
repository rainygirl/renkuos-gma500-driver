/*
 * Poulsbo accelerant.
 *
 * app_server 가 이 모듈을 통해 화면을 다룬다. 모드 설정은 하지 않는다 -
 * BIOS 가 세운 파이프 B 의 상태를 그대로 보고하고, 대신 하드웨어 커서를
 * 제공한다. 그것만으로도 소프트웨어 커서의 저장·복원·합성이 사라진다.
 *
 * 커서 레지스터 규칙은 실기기에서 확인한 것이다:
 *   CURBCNTR = (1<<28) 파이프B | (1<<26) 감마 | 0x27 (64x64 ARGB)
 *   CURBBASE = 물리 주소 (GTT 오프셋이 아니다 - Poulsbo 는 cursor_needs_phys)
 *   CURBPOS  = (y<<16) | x, 음수는 각 필드의 비트 15 로 부호를 준다
 */
#include <Accelerant.h>
#include <Drivers.h>
#include <GraphicsDefs.h>
#include <OS.h>
#include <video_overlay.h>

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <syslog.h>
#include <unistd.h>

#include "overlay_regs.h"
#include "poulsbo.h"

static int sDeviceFD = -1;
static area_id sSharedClone = -1;
static area_id sRegistersClone = -1;
static area_id sFramebufferClone = -1;
static area_id sCursorClone = -1;
static poulsbo_shared_info* sShared = NULL;
static uint8* sRegisters = NULL;
static uint8* sFramebuffer = NULL;
static uint8* sCursor = NULL;
static engine_token sEngineToken = { 1, B_2D_ACCELERATION, NULL };
static uint16 sHotX = 0;
static uint16 sHotY = 0;
static bool sCursorVisible = false;



static void
write32(uint32 offset, uint32 value)
{
	*(volatile uint32*)(sRegisters + offset) = value;
}


static uint32
read32(uint32 offset)
{
	return *(volatile uint32*)(sRegisters + offset);
}


static uint32
sgx_read(uint32 offset)
{
	return *(volatile uint32*)(sRegisters + PSB_SGX_OFFSET + offset);
}


static void
sgx_write(uint32 offset, uint32 value)
{
	*(volatile uint32*)(sRegisters + PSB_SGX_OFFSET + offset) = value;
}


/* 명령을 2D 슬레이브 포트에 밀어 넣는다. FIFO 가 빌 때까지 기다리되 무한히
   돌지는 않는다 - 엔진이 응답하지 않으면 그냥 포기한다. app_server 를 붙잡고
   있는 것보다 그림 한 번 빠지는 편이 낫다. */
static void
submit_2d(const uint32* commands, int count)
{
	int spin;
	int i;

	for (spin = 0; spin < 100000; spin++) {
		if ((int)(sgx_read(PSB_CR_2D_SOCIF) & PSB_C2_SOCIF_FREESPACE_MASK)
				>= count)
			break;
	}
	for (i = 0; i < count; i++)
		sgx_write(PSB_SGX_2D_SLAVE_PORT + i * 4, commands[i]);
	(void)sgx_read(PSB_SGX_2D_SLAVE_PORT + (count - 1) * 4);
}


static void
fill_rect_2d(uint16 left, uint16 top, uint16 right, uint16 bottom,
	uint32 colour, uint32 rop)
{
	uint32 commands[8];

	if (right < left || bottom < top)
		return;

	commands[0] = PSB_2D_FENCE_BH;
	commands[1] = PSB_2D_DST_SURF_BH | PSB_2D_DST_8888ARGB
		| sShared->bytes_per_row;
	commands[2] = 0;
	commands[3] = PSB_2D_BLIT_BH | rop;
	commands[4] = colour;
	commands[5] = ((uint32)left << PSB_2D_XSTART_SHIFT) | top;
	commands[6] = ((uint32)(right - left + 1) << PSB_2D_XSIZE_SHIFT)
		| (uint32)(bottom - top + 1);
	commands[7] = PSB_2D_FLUSH_BH;
	submit_2d(commands, 8);
}


static void
arm_cursor(void)
{
	/* base 를 다시 쓰는 것이 더블 버퍼 갱신 신호다.
	   감마는 켜지 않는다 - 이 파이프의 팔레트 LUT 는 초기화돼 있지 않고
	   (DSPBCNTR 의 감마 비트도 꺼져 있다) 커서만 그 LUT 를 통과시키면
	   검정 테두리가 흰색과 섞여 깨져 보인다. 실기기에서 확인했다. */
	write32(PSB_CURBCNTR, sCursorVisible
		? (PSB_MCURSOR_PIPE_B | PSB_CURSOR_MODE_64_ARGB)
		: PSB_CURSOR_MODE_DISABLE);
	write32(PSB_CURBBASE, sCursorVisible ? sShared->cursor_physical : 0);
}


static status_t
init_common(int fd, bool isClone)
{
	poulsbo_private_data data;

	sDeviceFD = fd;
	data.magic = POULSBO_PRIVATE_MAGIC;
	if (ioctl(sDeviceFD, POULSBO_GET_PRIVATE_DATA, &data, sizeof(data)) != 0)
		return errno != 0 ? (status_t)errno : B_ERROR;

	sSharedClone = clone_area("poulsbo shared clone", (void**)&sShared,
		B_ANY_ADDRESS, B_READ_AREA | B_WRITE_AREA, data.shared_info_area);
	if (sSharedClone < B_OK)
		return sSharedClone;

	sRegistersClone = clone_area("poulsbo regs clone", (void**)&sRegisters,
		B_ANY_ADDRESS, B_READ_AREA | B_WRITE_AREA, sShared->registers_area);
	if (sRegistersClone < B_OK)
		return sRegistersClone;

	sFramebufferClone = clone_area("poulsbo fb clone", (void**)&sFramebuffer,
		B_ANY_ADDRESS, B_READ_AREA | B_WRITE_AREA, sShared->framebuffer_area);
	if (sFramebufferClone < B_OK)
		return sFramebufferClone;

	sCursorClone = clone_area("poulsbo cursor clone", (void**)&sCursor,
		B_ANY_ADDRESS, B_READ_AREA | B_WRITE_AREA, sShared->cursor_area);
	if (sCursorClone < B_OK)
		return sCursorClone;

	return B_OK;
}


static void overlay_shutdown(void);


static void
uninit_common(void)
{
	if (sCursorClone >= B_OK) delete_area(sCursorClone);
	if (sFramebufferClone >= B_OK) delete_area(sFramebufferClone);
	if (sRegistersClone >= B_OK) delete_area(sRegistersClone);
	if (sSharedClone >= B_OK) delete_area(sSharedClone);
	sCursorClone = sFramebufferClone = sRegistersClone = sSharedClone = -1;
}


static status_t
poulsbo_init_accelerant(int fd)
{
	status_t status = init_common(fd, false);
	if (status != B_OK)
		return status;
	sCursorVisible = false;
	arm_cursor();

	/* 2D 엔진의 주소 기준. 리눅스는 여기에 GTT 창 주소를 넣지만 이 기기에서는
	   프레임버퍼의 물리 주소여야 실제로 그려진다 - poulsbo.h 의 설명 참고. */
	sgx_write(PSB_CR_BIF_TWOD_REQ_BASE, sShared->framebuffer_physical);
	(void)sgx_read(PSB_CR_BIF_TWOD_REQ_BASE);
	return B_OK;
}


static void
poulsbo_uninit_accelerant(void)
{
	sCursorVisible = false;
	if (sRegisters != NULL) {
		arm_cursor();
		overlay_shutdown();
	}
	uninit_common();
}


static ssize_t
poulsbo_accelerant_clone_info_size(void)
{
	return B_PATH_NAME_LENGTH;
}


static void
poulsbo_get_accelerant_clone_info(void* data)
{
	strcpy((char*)data, "/dev/graphics/poulsbo");
}


static status_t
poulsbo_clone_accelerant(void* data)
{
	int fd = open((const char*)data, B_READ_WRITE);
	if (fd < 0)
		return errno;
	return init_common(fd, true);
}


static status_t
poulsbo_get_accelerant_device_info(accelerant_device_info* info)
{
	info->version = B_ACCELERANT_VERSION;
	strcpy(info->name, "Intel SCH US15W (Poulsbo) / GMA500");
	strcpy(info->chipset, "GMA500");
	strcpy(info->serial_no, "");
	info->memory = sShared->framebuffer_size;
	info->dac_speed = sShared->current_mode.timing.pixel_clock / 1000;
	return B_OK;
}


static uint32
poulsbo_accelerant_mode_count(void)
{
	return 1;
}


static status_t
poulsbo_get_mode_list(display_mode* modes)
{
	modes[0] = sShared->current_mode;
	return B_OK;
}


static status_t
poulsbo_propose_display_mode(display_mode* target, const display_mode* low,
	const display_mode* high)
{
	/* 패널은 고정이다. 들어온 요청이 무엇이든 지금 모드로 되돌려 준다. */
	*target = sShared->current_mode;
	return B_OK;
}


static status_t
poulsbo_set_display_mode(display_mode* mode)
{
	/* 모드를 바꾸지 않는다. 같은 모드 요청만 성공으로 친다. */
	if (mode->virtual_width != sShared->current_mode.virtual_width
		|| mode->virtual_height != sShared->current_mode.virtual_height)
		return B_BAD_VALUE;
	return B_OK;
}


static status_t
poulsbo_get_display_mode(display_mode* mode)
{
	*mode = sShared->current_mode;
	return B_OK;
}


static status_t
poulsbo_get_frame_buffer_config(frame_buffer_config* config)
{
	config->frame_buffer = sFramebuffer;
	config->frame_buffer_dma = (void*)sShared->framebuffer_physical;
	config->bytes_per_row = sShared->bytes_per_row;
	return B_OK;
}


static status_t
poulsbo_get_pixel_clock_limits(display_mode* mode, uint32* low, uint32* high)
{
	*low = mode->timing.pixel_clock;
	*high = mode->timing.pixel_clock;
	return B_OK;
}


static uint32
poulsbo_dpms_capabilities(void)
{
	return B_DPMS_ON;
}


static uint32
poulsbo_dpms_mode(void)
{
	return B_DPMS_ON;
}


static status_t
poulsbo_set_dpms_mode(uint32 mode)
{
	return mode == B_DPMS_ON ? B_OK : B_UNSUPPORTED;
}


static void
poulsbo_move_cursor(uint16 x, uint16 y)
{
	int32 px = (int32)x - (int32)sHotX;
	int32 py = (int32)y - (int32)sHotY;
	uint32 position = 0;

	if (px < 0) {
		position |= PSB_CURSOR_POS_SIGN << PSB_CURSOR_X_SHIFT;
		px = -px;
	}
	if (py < 0) {
		position |= PSB_CURSOR_POS_SIGN << PSB_CURSOR_Y_SHIFT;
		py = -py;
	}
	position |= ((uint32)px & 0x7fff) << PSB_CURSOR_X_SHIFT;
	position |= ((uint32)py & 0x7fff) << PSB_CURSOR_Y_SHIFT;

	write32(PSB_CURBPOS, position);
	write32(PSB_CURBBASE, sCursorVisible ? sShared->cursor_physical : 0);
}


static void
poulsbo_show_cursor(bool visible)
{
	sCursorVisible = visible;
	arm_cursor();
}


static status_t
poulsbo_set_cursor_bitmap(uint16 width, uint16 height, uint16 hotX,
	uint16 hotY, color_space space, uint16 bytesPerRow, const uint8* data)
{
	uint16 row;

	if (width > POULSBO_CURSOR_WIDTH || height > POULSBO_CURSOR_HEIGHT)
		return B_UNSUPPORTED;
	if (space != B_RGBA32 && space != B_RGB32)
		return B_UNSUPPORTED;

	memset(sCursor, 0, POULSBO_CURSOR_BYTES);
	for (row = 0; row < height; row++) {
		memcpy(sCursor + row * POULSBO_CURSOR_WIDTH * 4,
			data + row * bytesPerRow, width * 4);
	}
	sHotX = hotX;
	sHotY = hotY;
	arm_cursor();
	return B_OK;
}


static status_t
poulsbo_set_cursor_shape(uint16 width, uint16 height, uint16 hotX,
	uint16 hotY, const uint8* andMask, const uint8* xorMask)
{
	/* 옛 2색 커서. 하드웨어는 ARGB 만 아니까 흑백으로 펼쳐 준다. */
	uint16 x, y;
	uint16 stride = (width + 7) / 8;

	if (width > POULSBO_CURSOR_WIDTH || height > POULSBO_CURSOR_HEIGHT)
		return B_UNSUPPORTED;

	memset(sCursor, 0, POULSBO_CURSOR_BYTES);
	for (y = 0; y < height; y++) {
		for (x = 0; x < width; x++) {
			uint8 bit = 0x80 >> (x & 7);
			bool opaque = (andMask[y * stride + x / 8] & bit) == 0;
			bool black = (xorMask[y * stride + x / 8] & bit) == 0;
			uint32* pixel = (uint32*)(sCursor
				+ (y * POULSBO_CURSOR_WIDTH + x) * 4);
			if (!opaque)
				*pixel = 0;
			else
				*pixel = black ? 0xff000000 : 0xffffffff;
		}
	}
	sHotX = hotX;
	sHotY = hotY;
	arm_cursor();
	return B_OK;
}


static uint32
poulsbo_accelerant_engine_count(void)
{
	return 1;
}


static void
poulsbo_wait_engine_idle(void)
{
	int spin;
	for (spin = 0; spin < 1000000; spin++) {
		if ((sgx_read(PSB_CR_2D_BLIT_STATUS) & PSB_C2B_STATUS_BUSY) == 0)
			return;
	}
}


static status_t
poulsbo_sync_to_token(sync_token* token)
{
	/* 하드웨어가 주는 것은 "완료한 블릿 수"와 busy 비트뿐이라, 토큰별로
	   기다리는 대신 엔진이 놀 때까지 기다린다. 보수적이지만 틀리지 않는다. */
	poulsbo_wait_engine_idle();
	return B_OK;
}


static status_t
poulsbo_get_sync_token(engine_token* engineToken, sync_token* token)
{
	token->engine_id = engineToken->engine_id;
	token->counter = sgx_read(PSB_CR_2D_BLIT_STATUS) & 0x00ffffff;
	return B_OK;
}


static status_t
poulsbo_acquire_engine(uint32 capabilities, uint32 maxWait, sync_token* token,
	engine_token** _engineToken)
{
	if (token != NULL)
		poulsbo_sync_to_token(token);
	*_engineToken = &sEngineToken;
	return B_OK;
}


static status_t
poulsbo_release_engine(engine_token* engineToken, sync_token* token)
{
	if (token != NULL)
		poulsbo_get_sync_token(engineToken, token);
	return B_OK;
}


static void
poulsbo_screen_to_screen_blit(engine_token* engineToken, blit_params* list,
	uint32 count)
{
	uint32 commands[10];
	uint32 index;

	for (index = 0; index < count; index++) {
		blit_params* p = &list[index];
		uint16 width = p->width + 1;
		uint16 height = p->height + 1;
		uint16 sourceX = p->src_left;
		uint16 sourceY = p->src_top;
		uint16 destX = p->dest_left;
		uint16 destY = p->dest_top;
		uint32 direction;

		/* 겹치는 복사는 방향을 맞춰야 자기 꼬리를 밟지 않는다. */
		if ((int)sourceX - (int)destX < 0) {
			direction = ((int)sourceY - (int)destY < 0)
				? PSB_2D_COPYORDER_BR2TL : PSB_2D_COPYORDER_TR2BL;
		} else {
			direction = ((int)sourceY - (int)destY < 0)
				? PSB_2D_COPYORDER_BL2TR : PSB_2D_COPYORDER_TL2BR;
		}
		if (direction == PSB_2D_COPYORDER_BR2TL
			|| direction == PSB_2D_COPYORDER_TR2BL) {
			sourceX += width - 1;
			destX += width - 1;
		}
		if (direction == PSB_2D_COPYORDER_BR2TL
			|| direction == PSB_2D_COPYORDER_BL2TR) {
			sourceY += height - 1;
			destY += height - 1;
		}

		commands[0] = PSB_2D_FENCE_BH;
		commands[1] = PSB_2D_DST_SURF_BH | PSB_2D_DST_8888ARGB
			| sShared->bytes_per_row;
		commands[2] = 0;
		commands[3] = PSB_2D_SRC_SURF_BH | PSB_2D_SRC_8888ARGB
			| sShared->bytes_per_row;
		commands[4] = 0;
		commands[5] = PSB_2D_SRC_OFF_BH
			| ((uint32)sourceX << PSB_2D_XSTART_SHIFT) | sourceY;
		commands[6] = PSB_2D_BLIT_BH | PSB_2D_USE_PAT | PSB_2D_ROP3_SRCCOPY
			| direction;
		commands[7] = ((uint32)destX << PSB_2D_XSTART_SHIFT) | destY;
		commands[8] = ((uint32)width << PSB_2D_XSIZE_SHIFT) | height;
		commands[9] = PSB_2D_FLUSH_BH;
		submit_2d(commands, 10);
	}
}


static void
poulsbo_fill_rectangle(engine_token* engineToken, uint32 colour,
	fill_rect_params* list, uint32 count)
{
	uint32 index;
	for (index = 0; index < count; index++) {
		fill_rect_2d(list[index].left, list[index].top, list[index].right,
			list[index].bottom, colour, PSB_2D_ROP3_PATCOPY);
	}
}


static void
poulsbo_invert_rectangle(engine_token* engineToken, fill_rect_params* list,
	uint32 count)
{
	uint32 index;
	for (index = 0; index < count; index++) {
		fill_rect_2d(list[index].left, list[index].top, list[index].right,
			list[index].bottom, 0, PSB_2D_ROP3_DSTINVERT);
	}
}




//	#pragma mark - 오버레이


/* 오버레이 엔진은 YUV 를 받아 확대·축소한다. 레지스터 이미지는
   overlay_regs.c(Poulsback 의 것을 옮긴 것)가 만들고, 여기서는 Haiku 의
   훅을 그 입력으로 옮기고, 켜는 순서를 지킨다:

     1. 꺼져 있던 오버레이는 먼저 꺼진 이미지(OCMD 0, 파이프 비트만)를
        적재하고 기다린다 - 픽셀을 가져오지 않는 주소 확인이다.
     2. 선형 감마를 쓴다.
     3. 프레임을 적재한다.

   적재는 다음 vblank 에 일어난다. 이미지 페이지는 하나뿐이라 새로 쓰기 전에
   앞의 적재가 끝났는지 본다. 끝난 뒤에는 기다리지 않는다 - app_server 의
   스레드를 프레임마다 한 프레임씩 붙잡지 않으려는 것이다.

   버퍼는 드라이버가 GTT 의 오버레이 창에 묶어 준 시스템 RAM 이다. 버퍼마다
   드라이버의 영역을 B_CLONEABLE_AREA 로 clone 한다 - app_server 가 앱에
   넘겨줄 때(Overlay::_UpdateClientData) 그 영역을 다시 clone 하기 때문이다.
   그 메모리는 캐시를 거치고 디스플레이 엔진은 캐시를 보지 않으므로, 적재
   전에 보일 버퍼와 레지스터 이미지를 clflush 로 RAM 에 내린다. 앱이 쓴
   줄도 같은 물리 주소라 함께 내려간다. */

#define OVERLAY_MAX_BUFFERS		8
#define OVERLAY_LOAD_TIMEOUT	100000		/* 24 Hz 의 두 프레임 */

typedef struct {
	overlay_buffer	buffer;
	uint32			offset;		/* 창 안의 위치 */
	uint32			size;
	area_id			clone;
	bool			used;
} poulsbo_overlay;

static poulsbo_overlay sOverlays[OVERLAY_MAX_BUFFERS];
static area_id sImageClone = -1;
static uint8* sImage = NULL;
static uint32 sImageOffset = 0;		/* 레지스터 이미지 페이지, 창 안 */
static uint32 sImagePhysical = 0;
static bool sImageAllocated = false;
static struct poulsback_overlay_image sShadow;
static uint32 sTables[5];			/* 계수표를 만든 원본·창 크기와 형식 */
static bool sOverlayTokenUsed = false;
static bool sOverlayOn = false;
static bool sOverlayBuffer1 = false;
static bool sOverlayHeld = false;	/* 적재가 끝내 오지 않았다 */
static bool sOverlayPending = false;	/* 적재를 기다리는 쓰기가 있다 */
static bool sFifoSet = false;


static void
free_overlay_memory(uint32 offset)
{
	poulsbo_overlay_memory memory;

	memory.magic = POULSBO_PRIVATE_MAGIC;
	memory.size = 0;
	memory.offset = offset;
	memory.physical = 0;
	ioctl(sDeviceFD, POULSBO_FREE_OVERLAY_MEMORY, &memory, sizeof(memory));
}


/* 드라이버에서 페이지를 받아 이 팀에 clone 한다. */
static bool
overlay_memory(uint32 size, uint32* _offset, uint32* _physical,
	area_id* _clone, uint8** _address)
{
	poulsbo_overlay_memory memory;

	memory.magic = POULSBO_PRIVATE_MAGIC;
	memory.size = size;
	memory.offset = 0;
	memory.physical = 0;
	memory.area = -1;
	if (ioctl(sDeviceFD, POULSBO_ALLOCATE_OVERLAY_MEMORY, &memory,
			sizeof(memory)) != 0)
		return false;
	*_clone = clone_area("poulsbo overlay buffer", (void**)_address,
		B_ANY_ADDRESS, B_READ_AREA | B_WRITE_AREA | B_CLONEABLE_AREA,
		memory.area);
	if (*_clone < B_OK) {
		free_overlay_memory(memory.offset);
		return false;
	}
	*_offset = memory.offset;
	if (_physical != NULL)
		*_physical = memory.physical;
	return true;
}


/* 레지스터 이미지 페이지를 하나 잡는다. 오버레이가 처음 요청될 때 한
   번만 한다. */
static bool
overlay_ready(void)
{
	if (sShared->overlay_window_size == 0 || sOverlayHeld)
		return false;
	if (!sImageAllocated) {
		if (!overlay_memory(B_PAGE_SIZE, &sImageOffset, &sImagePhysical,
				&sImageClone, &sImage))
			return false;
		sImageAllocated = true;
	}
	return true;
}


/* [address, address + size) 의 캐시 줄을 RAM 에 내린다. Atom 의 캐시
   줄은 64 바이트다. mfence 로 앞뒤의 쓰기와 순서를 맞춘다. */
static void
flush_cache(const uint8* address, uint32 size)
{
	const uint8* line = (const uint8*)((addr_t)address & ~(addr_t)63);
	const uint8* end = address + size;

	__asm__ __volatile__("mfence" ::: "memory");
	for (; line < end; line += 64)
		__asm__ __volatile__("clflush %0" :: "m"(*line));
	__asm__ __volatile__("mfence" ::: "memory");
}


static bool
overlay_wait_loaded(void)
{
	bigtime_t end;
	int attempt;

	if (!sOverlayPending)
		return true;
	for (attempt = 0; attempt < 2; attempt++) {
		end = system_time() + OVERLAY_LOAD_TIMEOUT;
		while (system_time() < end) {
			if ((read32(PSB_DOVSTA) & PSB_OVL_LOADED) != 0) {
				sOverlayPending = false;
				return true;
			}
			snooze(500);
		}
		/* 한 번은 다시 써 본다 */
		syslog(LOG_WARNING, "poulsbo: overlay load missed (DOVSTA %08lx, "
			"PIPEBSTAT %08lx)\n", (unsigned long)read32(PSB_DOVSTA),
			(unsigned long)read32(PSB_PIPEBSTAT));
		write32(PSB_OVADD, sImagePhysical | 1);
		(void)read32(PSB_OVADD);
	}
	/* 엔진의 상태를 알 수 없다. 이 부팅 동안은 오버레이를 더 쓰지 않는다 -
	   app_server 는 오버레이 없이 그린다. */
	sOverlayHeld = true;
	sOverlayPending = false;
	syslog(LOG_ERR, "poulsbo: overlay held, it no longer loads\n");
	return false;
}


/* 그림자 이미지를 페이지에 쓰고 적재를 건다. 앞의 적재는 끝나 있어야 한다. */
static void
overlay_load(void)
{
	memcpy(sImage, &sShadow, sizeof(sShadow));
	flush_cache(sImage, sizeof(sShadow));
	write32(PSB_OVADD, sImagePhysical | 1);
	(void)read32(PSB_OVADD);
	sOverlayPending = true;
}


static void
overlay_gamma(void)
{
	static const uint32 kGamma[] = { 0x080808, 0x101010, 0x202020, 0x404040,
		0x808080, 0xc0c0c0 };
	uint32 i;

	for (i = 0; i < sizeof(kGamma) / sizeof(kGamma[0]); i++)
		write32(PSB_OGAMC0 - 4 * i, kGamma[i]);
}


/* 디스플레이 FIFO 를 EMGD 의 분할로 나누고 SGX 의 메모리 우선순위를
   디스플레이 아래로 내린다. gma500 의 분할은 오버레이에 한두 캐시라인만
   남겨, 메모리가 바쁠 때 확대한 영상이 언더런을 냈다(Poulsback, HW-OVL-007).
   처음 켤 때 한 번 쓰고 그대로 둔다. */
static void
overlay_fifo(void)
{
	if (sFifoSet)
		return;
	syslog(LOG_INFO, "poulsbo: overlay FIFO split, DSPARB %08lx -> %08x, "
		"G_DEBUG %08lx\n", (unsigned long)read32(PSB_DSPARB), PSB_DSPARB_EMGD,
		(unsigned long)read32(PSB_G_DEBUG));
	write32(PSB_DSPARB, PSB_DSPARB_EMGD);
	write32(PSB_G_DEBUG, read32(PSB_G_DEBUG) | PSB_G_DEBUG_DISPLAY_FIRST);
	(void)read32(PSB_G_DEBUG);
	sFifoSet = true;
}


static void
overlay_off(void)
{
	if (!sOverlayOn || sOverlayHeld)
		return;
	if (!overlay_wait_loaded())
		return;
	poulsback_overlay_word(&sShadow, POULSBACK_OVL_OCMD) = 0;
	overlay_load();
	overlay_wait_loaded();
	sOverlayOn = false;
	sOverlayBuffer1 = false;
}


/* accelerant 를 내릴 때: 엔진이 풀릴 페이지를 읽지 않게 끄고, 잡은 메모리를
   돌려준다. 드라이버도 장치가 닫힐 때 남은 것을 풀지만, 끄는 것은 여기서만
   할 수 있다. */
static void
overlay_shutdown(void)
{
	int i;

	overlay_off();
	for (i = 0; i < OVERLAY_MAX_BUFFERS; i++) {
		if (sOverlays[i].used) {
			delete_area(sOverlays[i].clone);
			free_overlay_memory(sOverlays[i].offset);
			sOverlays[i].used = false;
		}
	}
	if (sImageAllocated) {
		delete_area(sImageClone);
		/* 적재가 끝나지 않은 엔진이 읽을 수 있는 페이지는 돌려주지
		   않는다 - 장치가 닫힐 때 드라이버가 푼다 */
		if (!sOverlayHeld)
			free_overlay_memory(sImageOffset);
	}
	sImageAllocated = false;
	sImageClone = -1;
	sImage = NULL;
}


static uint32
poulsbo_overlay_count(const display_mode* mode)
{
	return sShared->overlay_window_size > 0 ? 1 : 0;
}


static const uint32*
poulsbo_overlay_supported_spaces(const display_mode* mode)
{
	/* B_YCbCr422 은 Y0 Cb Y1 Cr 순서 - 엔진의 YUYV(OCMD 0x2000)다.
	   B_RGB32 는 B G R X 바이트로, 엔진이 변환기를 건너뛰고 보여 준다
	   (너비 960 까지). */
	static const uint32 kSpaces[] = { B_YCbCr422, B_RGB32, 0 };
	return kSpaces;
}


static uint32
poulsbo_overlay_supported_features(uint32 colorSpace)
{
	return B_OVERLAY_COLOR_KEY | B_OVERLAY_HORIZONTAL_FILTERING
		| B_OVERLAY_VERTICAL_FILTERING;
}


static const overlay_buffer*
poulsbo_allocate_overlay_buffer(color_space space, uint16 width, uint16 height)
{
	uint32 bytesPerPixel, bytesPerRow, size, offset;
	area_id clone;
	uint8* address;
	int i;

	switch (space) {
		case B_YCbCr422:
			bytesPerPixel = 2;
			if (width > POULSBACK_OVL_SRC_MAX_W
				|| height > POULSBACK_OVL_SRC_MAX_H)
				return NULL;
			break;
		case B_RGB32:
			bytesPerPixel = 4;
			if (width > POULSBACK_OVL_SRC_MAX_W_RGB
				|| height > POULSBACK_OVL_SRC_MAX_H_RGB)
				return NULL;
			break;
		default:
			return NULL;
	}
	if (width < 4 || height < 4 || !overlay_ready())
		return NULL;

	for (i = 0; i < OVERLAY_MAX_BUFFERS; i++) {
		if (!sOverlays[i].used)
			break;
	}
	if (i == OVERLAY_MAX_BUFFERS)
		return NULL;

	/* 엔진은 64 바이트 단위로 줄을 읽고, 피치는 64 의 배수여야 한다 */
	bytesPerRow = ((uint32)width * bytesPerPixel + 63) & ~63u;
	size = bytesPerRow * height;
	if (!overlay_memory(size, &offset, NULL, &clone, &address))
		return NULL;

	memset(&sOverlays[i], 0, sizeof(sOverlays[i]));
	sOverlays[i].buffer.space = space;
	sOverlays[i].buffer.width = width;
	sOverlays[i].buffer.height = height;
	sOverlays[i].buffer.bytes_per_row = bytesPerRow;
	sOverlays[i].buffer.buffer = address;
	sOverlays[i].buffer.buffer_dma
		= (void*)(addr_t)(sShared->overlay_window_gtt + offset);
	sOverlays[i].offset = offset;
	sOverlays[i].size = size;
	sOverlays[i].clone = clone;
	sOverlays[i].used = true;
	return &sOverlays[i].buffer;
}


static poulsbo_overlay*
find_overlay(const overlay_buffer* buffer)
{
	int i;
	for (i = 0; i < OVERLAY_MAX_BUFFERS; i++) {
		if (sOverlays[i].used && &sOverlays[i].buffer == buffer)
			return &sOverlays[i];
	}
	return NULL;
}


static status_t
poulsbo_release_overlay_buffer(const overlay_buffer* buffer)
{
	poulsbo_overlay* overlay = find_overlay(buffer);
	uint32 base;

	if (overlay == NULL)
		return B_BAD_VALUE;
	/* 지금 보이는 버퍼라면 먼저 끈다 - 풀린 페이지를 엔진이 읽게 둘 수 없다 */
	base = sShared->overlay_window_gtt + overlay->offset;
	if (sOverlayOn) {
		uint32 shown = poulsback_overlay_word(&sShadow, POULSBACK_OVL_OBUF_0Y);
		if (shown >= base && shown < base + overlay->size)
			overlay_off();
	}
	delete_area(overlay->clone);
	free_overlay_memory(overlay->offset);
	overlay->used = false;
	return B_OK;
}


static status_t
poulsbo_get_overlay_constraints(const display_mode* mode,
	const overlay_buffer* buffer, overlay_constraints* constraints)
{
	if (constraints == NULL || buffer == NULL)
		return B_BAD_VALUE;
	memset(constraints, 0, sizeof(overlay_constraints));

	/* 원본의 시작과 너비는 짝수여야 한다 (4:2:2 의 화소 쌍) */
	constraints->view.h_alignment = 1;
	constraints->view.v_alignment = 0;
	constraints->view.width_alignment = 1;
	constraints->view.height_alignment = 0;
	constraints->view.width.min = 4;
	constraints->view.height.min = 4;
	constraints->view.width.max = buffer->width;
	constraints->view.height.max = buffer->height;

	constraints->window.h_alignment = 0;
	constraints->window.v_alignment = 0;
	constraints->window.width_alignment = 0;
	constraints->window.height_alignment = 0;
	constraints->window.width.min = 2;
	constraints->window.height.min = 2;
	constraints->window.width.max = mode->virtual_width;
	constraints->window.height.max = mode->virtual_height;

	/* 확대는 얼마든지, 축소는 4 배 미만 */
	constraints->h_scale.min = 0.26f;
	constraints->h_scale.max = 16.0f;
	constraints->v_scale.min = 0.26f;
	constraints->v_scale.max = 16.0f;
	return B_OK;
}


static overlay_token
poulsbo_allocate_overlay(void)
{
	if (sOverlayTokenUsed || !overlay_ready())
		return NULL;
	sOverlayTokenUsed = true;
	return (overlay_token)&sOverlayTokenUsed;
}


static status_t
poulsbo_release_overlay(overlay_token token)
{
	if (token != (overlay_token)&sOverlayTokenUsed)
		return B_BAD_VALUE;
	overlay_off();
	sOverlayTokenUsed = false;
	return B_OK;
}


static status_t
poulsbo_configure_overlay(overlay_token token, const overlay_buffer* buffer,
	const overlay_window* window, const overlay_view* view)
{
	struct poulsback_overlay_source source;
	struct poulsback_overlay_dest dest;
	poulsbo_overlay* overlay;
	int32 left, top, right, bottom;
	int32 srcLeft, srcTop, srcRight, srcBottom;
	uint32 modeWidth = sShared->current_mode.virtual_width;
	uint32 modeHeight = sShared->current_mode.virtual_height;
	uint32 tables[5];
	uint32 keyRGB, keyIgnore;
	bool keyOn;

	if (token != (overlay_token)&sOverlayTokenUsed)
		return B_BAD_VALUE;
	if (sOverlayHeld)
		return B_ERROR;

	if (buffer == NULL || window == NULL || view == NULL) {
		overlay_off();
		return B_OK;
	}
	overlay = find_overlay(buffer);
	if (overlay == NULL || view->width == 0 || view->height == 0
		|| window->width == 0 || window->height == 0)
		return B_BAD_VALUE;

	/* 창을 화면 안으로 자르고, 잘린 만큼 원본도 같은 비율로 자른다 */
	left = window->h_start;
	top = window->v_start;
	right = left + window->width;
	bottom = top + window->height;
	if (left < 0) left = 0;
	if (top < 0) top = 0;
	if (right > (int32)modeWidth) right = modeWidth;
	if (bottom > (int32)modeHeight) bottom = modeHeight;
	/* 엔진은 짝수 시작과 크기만 받는다 */
	left = (left + 1) & ~1;
	top = (top + 1) & ~1;
	right &= ~1;
	bottom &= ~1;
	if (right - left < 2 || bottom - top < 2) {
		overlay_off();
		return B_OK;
	}

	srcLeft = view->h_start + (int32)(((int64)(left - window->h_start)
		* view->width) / window->width);
	srcRight = view->h_start + (int32)(((int64)(right - window->h_start)
		* view->width) / window->width);
	srcTop = view->v_start + (int32)(((int64)(top - window->v_start)
		* view->height) / window->height);
	srcBottom = view->v_start + (int32)(((int64)(bottom - window->v_start)
		* view->height) / window->height);
	if (srcRight > buffer->width) srcRight = buffer->width;
	if (srcBottom > buffer->height) srcBottom = buffer->height;
	srcLeft &= ~1;
	srcRight &= ~1;

	memset(&source, 0, sizeof(source));
	source.format = buffer->space == B_RGB32
		? POULSBACK_OVERLAY_XRGB8888 : POULSBACK_OVERLAY_YUYV;
	source.base[0] = sShared->overlay_window_gtt + overlay->offset;
	source.pitch[0] = buffer->bytes_per_row;
	source.pitch[1] = buffer->bytes_per_row;
	source.x = srcLeft < 0 ? 0 : srcLeft;
	source.y = srcTop < 0 ? 0 : srcTop;
	source.width = srcRight > (int32)source.x ? srcRight - source.x : 0;
	source.height = srcBottom > (int32)source.y ? srcBottom - source.y : 0;
	source.bt709 = false;

	dest.x = left;
	dest.y = top;
	dest.width = right - left;
	dest.height = bottom - top;
	dest.pipe = 1;		/* 패널은 파이프 B 에 있다 */

	if (poulsback_overlay_check(&source, &dest, modeWidth, modeHeight,
			sShared->current_mode.timing.pixel_clock)
			!= POULSBACK_OVERLAY_OK) {
		/* 엔진이 받지 않는 크기다. 보이던 것은 끈다 - app_server 는
		   오류를 받으면 그 영역을 직접 그린다. */
		overlay_off();
		return B_BAD_VALUE;
	}

	/* 컬러 키: 1 차 평면의 화소가 키와 같은 곳에만 오버레이가 보인다.
	   Haiku 의 마스크는 비교할 비트, 엔진의 마스크는 무시할 비트다. */
	keyOn = (window->flags & B_OVERLAY_COLOR_KEY) != 0;
	keyRGB = ((uint32)window->red.value << 16)
		| ((uint32)window->green.value << 8) | window->blue.value;
	keyIgnore = ~(((uint32)window->red.mask << 16)
		| ((uint32)window->green.mask << 8) | window->blue.mask) & 0xffffff;

	if (!overlay_wait_loaded())
		return B_ERROR;

	if (!sOverlayOn) {
		overlay_fifo();
		poulsback_overlay_build_off(&sShadow, POULSBACK_OVERLAY_POULSBO, 1);
		memset(sTables, 0, sizeof(sTables));
		overlay_load();
		if (!overlay_wait_loaded())
			return B_ERROR;
		overlay_gamma();
	}

	poulsback_overlay_build(&sShadow, POULSBACK_OVERLAY_POULSBO, &source,
		&dest, keyOn, keyRGB, sOverlayBuffer1);
	if (keyOn) {
		poulsback_overlay_word(&sShadow, POULSBACK_OVL_DCLRKM)
			= 0x80000000u | keyIgnore;
	}
	tables[0] = source.width;
	tables[1] = source.height;
	tables[2] = dest.width;
	tables[3] = dest.height;
	tables[4] = source.format;
	if (memcmp(tables, sTables, sizeof(tables)) != 0) {
		if (!poulsback_overlay_build_coefficients(&sShadow,
				POULSBACK_OVERLAY_POULSBO, &source, &dest)) {
			overlay_off();
			return B_ERROR;
		}
		memcpy(sTables, tables, sizeof(tables));
	}
	/* 앱이 쓴 프레임을 RAM 에 내린다. 보일 줄만 내리면 되지만, 버퍼 전체가
	   720p 에서도 2 MB 남짓이라 단순하게 통째로 내린다. */
	flush_cache((const uint8*)buffer->buffer, overlay->size);
	overlay_load();
	sOverlayBuffer1 = !sOverlayBuffer1;
	sOverlayOn = true;
	return B_OK;
}


void*
get_accelerant_hook(uint32 feature, void* data)
{
	switch (feature) {
		case B_INIT_ACCELERANT:
			return (void*)poulsbo_init_accelerant;
		case B_UNINIT_ACCELERANT:
			return (void*)poulsbo_uninit_accelerant;
		case B_CLONE_ACCELERANT:
			return (void*)poulsbo_clone_accelerant;
		case B_ACCELERANT_CLONE_INFO_SIZE:
			return (void*)poulsbo_accelerant_clone_info_size;
		case B_GET_ACCELERANT_CLONE_INFO:
			return (void*)poulsbo_get_accelerant_clone_info;
		case B_GET_ACCELERANT_DEVICE_INFO:
			return (void*)poulsbo_get_accelerant_device_info;

		case B_ACCELERANT_MODE_COUNT:
			return (void*)poulsbo_accelerant_mode_count;
		case B_GET_MODE_LIST:
			return (void*)poulsbo_get_mode_list;
		case B_PROPOSE_DISPLAY_MODE:
			return (void*)poulsbo_propose_display_mode;
		case B_SET_DISPLAY_MODE:
			return (void*)poulsbo_set_display_mode;
		case B_GET_DISPLAY_MODE:
			return (void*)poulsbo_get_display_mode;
		case B_GET_FRAME_BUFFER_CONFIG:
			return (void*)poulsbo_get_frame_buffer_config;
		case B_GET_PIXEL_CLOCK_LIMITS:
			return (void*)poulsbo_get_pixel_clock_limits;

		case B_DPMS_CAPABILITIES:
			return (void*)poulsbo_dpms_capabilities;
		case B_DPMS_MODE:
			return (void*)poulsbo_dpms_mode;
		case B_SET_DPMS_MODE:
			return (void*)poulsbo_set_dpms_mode;

		case B_MOVE_CURSOR:
			return (void*)poulsbo_move_cursor;
		case B_SHOW_CURSOR:
			return (void*)poulsbo_show_cursor;
		case B_SET_CURSOR_BITMAP:
			return (void*)poulsbo_set_cursor_bitmap;
		case B_SET_CURSOR_SHAPE:
			return (void*)poulsbo_set_cursor_shape;

		case B_ACCELERANT_ENGINE_COUNT:
			return (void*)poulsbo_accelerant_engine_count;
		case B_ACQUIRE_ENGINE:
			return (void*)poulsbo_acquire_engine;
		case B_RELEASE_ENGINE:
			return (void*)poulsbo_release_engine;
		case B_WAIT_ENGINE_IDLE:
			return (void*)poulsbo_wait_engine_idle;
		case B_GET_SYNC_TOKEN:
			return (void*)poulsbo_get_sync_token;
		case B_SYNC_TO_TOKEN:
			return (void*)poulsbo_sync_to_token;

		case B_SCREEN_TO_SCREEN_BLIT:
			return (void*)poulsbo_screen_to_screen_blit;
		case B_FILL_RECTANGLE:
			return (void*)poulsbo_fill_rectangle;
		case B_INVERT_RECTANGLE:
			return (void*)poulsbo_invert_rectangle;

		case B_OVERLAY_COUNT:
			return (void*)poulsbo_overlay_count;
		case B_OVERLAY_SUPPORTED_SPACES:
			return (void*)poulsbo_overlay_supported_spaces;
		case B_OVERLAY_SUPPORTED_FEATURES:
			return (void*)poulsbo_overlay_supported_features;
		case B_ALLOCATE_OVERLAY_BUFFER:
			return (void*)poulsbo_allocate_overlay_buffer;
		case B_RELEASE_OVERLAY_BUFFER:
			return (void*)poulsbo_release_overlay_buffer;
		case B_GET_OVERLAY_CONSTRAINTS:
			return (void*)poulsbo_get_overlay_constraints;
		case B_ALLOCATE_OVERLAY:
			return (void*)poulsbo_allocate_overlay;
		case B_RELEASE_OVERLAY:
			return (void*)poulsbo_release_overlay;
		case B_CONFIGURE_OVERLAY:
			return (void*)poulsbo_configure_overlay;
	}
	return NULL;
}
