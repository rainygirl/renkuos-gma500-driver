/* 오버레이 엔진 시험: B_YCbCr422 (또는 B_RGB32) 비트맵을 오버레이로 띄운다.
 *
 *   ovyuv [yuv|rgb] [원본 폭 높이] [창 폭 높이] [초]
 *   ovyuv yuv 640 360 1280 720 10
 *
 * 원본과 창의 크기가 다르면 엔진이 확대·축소한다. 화면에는 컬러 바 여덟 개와
 * 그 아래 회색 계단, 가는 세로줄 무늬가 보여야 한다 - 줄무늬가 뭉개지는
 * 정도로 필터를 본다.
 *
 * 2026-12-18 이전의 libbe 에서 오버레이 비트맵의 Bits() 는 app_server 의
 * 주소를 돌려준다(upstream e021492944 이 고쳤다). 그 주소가 이 팀에 없으면
 * 그 수정과 같은 일을 직접 한다: app_server 에서 그 주소를 담은 영역을 찾아
 * clone 한다. accelerant 는 오버레이 창을 B_CLONEABLE_AREA 로 들인다.
 */
#include <Application.h>
#include <Bitmap.h>
#include <OS.h>
#include <View.h>
#include <Window.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint8*
client_bits(BBitmap* bitmap)
{
	uint8* bits = (uint8*)bitmap->Bits();
	area_info info;
	team_info team;
	int32 cookie = 0;
	ssize_t areaCookie = 0;

	if (bits == NULL)
		return NULL;
	if (area_for(bits) >= B_OK)
		return bits;

	while (get_next_team_info(&cookie, &team) == B_OK) {
		if (strstr(team.args, "app_server") == NULL)
			continue;
		while (get_next_area_info(team.team, &areaCookie, &info) == B_OK) {
			uint8* base = (uint8*)info.address;
			if (bits >= base && bits < base + info.size) {
				uint8* clone;
				area_id id = clone_area("ovyuv bits", (void**)&clone,
					B_ANY_ADDRESS, B_READ_AREA | B_WRITE_AREA, info.area);
				printf("app_server 의 영역 '%s' (%ld) 을 clone: %s\n",
					info.name, (long)info.area,
					id >= B_OK ? "됨" : strerror(id));
				return id >= B_OK ? clone + (bits - base) : NULL;
			}
		}
	}
	return NULL;
}


/* BT.601 제한 범위의 컬러 바: 흰 노 청록 초 자홍 빨 파 검 */
static const uint8 kBars[8][3] = {
	{ 235, 128, 128 }, { 210, 16, 146 }, { 170, 166, 16 }, { 145, 54, 34 },
	{ 106, 202, 222 }, { 81, 90, 240 }, { 41, 240, 110 }, { 16, 128, 128 }
};
static const uint32 kBarsRGB[8] = {
	0xffffff, 0xffff00, 0x00ffff, 0x00ff00, 0xff00ff, 0xff0000, 0x0000ff,
	0x000000
};


static void
fill(uint8* bits, int32 stride, int32 width, int32 height, bool yuv)
{
	for (int32 y = 0; y < height; y++) {
		uint8* row = bits + y * stride;
		for (int32 x = 0; x < width; x += 2) {
			uint8 Y, U, V;
			uint32 rgb;
			if (y < height * 2 / 3) {
				int bar = x * 8 / width;
				Y = kBars[bar][0];
				U = kBars[bar][1];
				V = kBars[bar][2];
				rgb = kBarsRGB[bar];
			} else if (y < height * 5 / 6) {
				int step = x * 16 / width;
				Y = 16 + step * 219 / 15;
				U = V = 128;
				rgb = (uint32)(step * 17) * 0x010101;
			} else {
				Y = (x / 2) % 2 ? 235 : 16;
				U = V = 128;
				rgb = (x / 2) % 2 ? 0xffffff : 0;
			}
			if (yuv) {
				row[x * 2 + 0] = Y;
				row[x * 2 + 1] = U;
				row[x * 2 + 2] = Y;
				row[x * 2 + 3] = V;
			} else {
				((uint32*)row)[x] = rgb;
				((uint32*)row)[x + 1] = rgb;
			}
		}
	}
}


class OverlayView : public BView {
public:
	OverlayView(BRect frame, BBitmap* bitmap)
		:
		BView(frame, "overlay", B_FOLLOW_ALL, B_WILL_DRAW),
		fBitmap(bitmap)
	{
	}

	virtual void AttachedToWindow()
	{
		rgb_color key;
		status_t status = SetViewOverlay(fBitmap, fBitmap->Bounds(), Bounds(),
			&key, B_FOLLOW_ALL,
			B_OVERLAY_FILTER_HORIZONTAL | B_OVERLAY_FILTER_VERTICAL);
		printf("SetViewOverlay: %s, 키 색 %d,%d,%d\n", strerror(status),
			key.red, key.green, key.blue);
		fflush(stdout);
		SetViewColor(key);
		SetLowColor(key);
	}

private:
	BBitmap* fBitmap;
};


int
main(int argc, char** argv)
{
	bool yuv = argc < 2 || strcmp(argv[1], "rgb") != 0;
	int32 srcWidth = argc > 3 ? atoi(argv[2]) : 640;
	int32 srcHeight = argc > 3 ? atoi(argv[3]) : 360;
	int32 winWidth = argc > 5 ? atoi(argv[4]) : srcWidth;
	int32 winHeight = argc > 5 ? atoi(argv[5]) : srcHeight;
	int seconds = argc > 6 ? atoi(argv[6]) : 10;

	BApplication app("application/x-vnd.rainygirl-ovyuv");
	BBitmap* bitmap = new BBitmap(BRect(0, 0, srcWidth - 1, srcHeight - 1),
		B_BITMAP_WILL_OVERLAY | B_BITMAP_RESERVE_OVERLAY_CHANNEL,
		yuv ? B_YCbCr422 : B_RGB32);
	if (bitmap->InitCheck() != B_OK) {
		printf("오버레이 비트맵을 못 만들었다: %s\n",
			strerror(bitmap->InitCheck()));
		return 1;
	}
	printf("%s %ldx%ld 비트맵, bytes_per_row %ld\n", yuv ? "YCbCr422" : "RGB32",
		(long)srcWidth, (long)srcHeight, (long)bitmap->BytesPerRow());

	if (bitmap->LockBits() != B_OK) {
		printf("LockBits 실패\n");
		return 1;
	}
	uint8* bits = client_bits(bitmap);
	if (bits == NULL) {
		printf("버퍼에 닿지 못했다\n");
		bitmap->UnlockBits();
		return 1;
	}
	fill(bits, bitmap->BytesPerRow(), srcWidth, srcHeight, yuv);
	bitmap->UnlockBits();

	BWindow* window = new BWindow(BRect(100, 60, 100 + winWidth - 1,
			60 + winHeight - 1), "overlay test", B_TITLED_WINDOW,
		B_QUIT_ON_WINDOW_CLOSE | B_NOT_ZOOMABLE);
	window->AddChild(new OverlayView(window->Bounds(), bitmap));
	window->Show();
	printf("%ldx%ld 창에 띄웠다. %d 초 뒤에 닫는다.\n", (long)winWidth,
		(long)winHeight, seconds);
	fflush(stdout);
	snooze((bigtime_t)seconds * 1000000);
	window->Lock();
	window->Quit();
	delete bitmap;
	return 0;
}
