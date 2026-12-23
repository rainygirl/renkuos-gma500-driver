# Haiku용 GMA500 드라이버

[English](README.md) | [한국어](README.ko.md) | [日本語](README.ja.md)

Sony VAIO P처럼 Intel SCH US15W(Poulsbo, 이른바 "GMA500")를 쓰는 기기를 위한
그래픽 드라이버입니다. 이 칩에서 Haiku가 **하드웨어 커서**를 쓸 수 있게 합니다.
VESA 드라이버로는 되지 않는 일입니다.

이 드라이버가 없으면 app_server가 마우스 포인터를 소프트웨어로 그립니다.
포인터가 움직일 때마다 그 아래 화면을 저장하고, 포인터를 그리고, 원래 픽셀을
되돌립니다. 2D 가속이 없는 1.33GHz Atom에서는 그 일이 눈에 보입니다. 이
드라이버를 쓰면 디스플레이 엔진이 스캔아웃 단계에서 포인터를 합성하므로 그
과정이 통째로 사라집니다.

## VAIO P용 RenkuOS에 기본 포함

[VAIO P용 RenkuOS 이미지](https://github.com/rainygirl/renkuos-sony-vaio-p-patch)에는
이 드라이버가 기본 시스템에 들어 있습니다. 예전 `gma500` 패키지보다 새 빌드이므로
따로 설치할 것이 없습니다. `gma500` 패키지는 pkgman 저장소에서 내렸습니다. 예전에
설치했다면 `pkgman uninstall gma500`으로 제거한 뒤 재부팅하십시오. 기본 시스템의
드라이버가 쓰입니다.

다른 Haiku 이미지에서는 소스에서 설치하십시오.

## 소스에서 설치

Haiku 기기에서:

```sh
make                      # 드라이버와 accelerant를 빌드
make install              # 둘 다 ~/config/non-packaged에 설치
```

그다음 재부팅합니다.

```sh
make uninstall            # 둘 다 제거. 재부팅하면 VESA로 돌아갑니다
```

## 잘 됐는지 확인

재부팅한 뒤:

```sh
ls /dev/graphics/
```

`vesa` 옆에 `poulsbo`가 보여야 합니다. app_server가 실제로 어느 쪽을 골랐는지는
이렇게 확인합니다.

```sh
listimage $(ps | grep [a]pp_server | head -1 | awk '{print $2}') | grep accelerant
```

`poulsbo.accelerant`가 나오면 성공입니다. `vesa.accelerant`가 나오면 드라이버가
선택되지 않은 것입니다.

## VESA로 되돌리기

pkgman으로 설치했다면:

```sh
pkgman uninstall gma500
```

소스에서 설치했다면:

```sh
make uninstall
```

어느 쪽이든 그다음 재부팅하십시오. `/dev/graphics/poulsbo`가 없으면 app_server가
스스로 VESA 드라이버로 돌아가므로, 드라이버가 잘못되어도 화면이 아주 사라지는
일은 생기지 않습니다. 만약 그런 상황이 오면 ssh로 접속해 파일을 지우면 됩니다.

## 2D 가속에 대하여

이 드라이버는 칩에 들어 있는 PowerVR SGX535 2D 엔진을 구동하며, 화면 간 복사와
사각형 채우기·반전 훅을 제공합니다. VAIO P에서 잰 결과 복사는 CPU가 같은 일을
할 때보다 약 13배 빠릅니다.

다만 Haiku의 app_server는 이 훅들을 호출하지 않으며, 이는 드라이버가 고칠 수 있는
문제가 아닙니다. `AccelerantHWInterface`는 언제나 주 메모리에 백버퍼를 잡습니다.
app_server는 각 프레임을 거기서 합성한 뒤 완성된 사각형만 화면으로 밀어 넣으므로,
블릿 훅이 대신할 수 있는 유일한 동작인 프레임버퍼 안에서의 복사를 아예 하지
않습니다. VAIO P에서 재 보면 800x500 창 끌기 한 걸음은 백버퍼 안 복사 2.4 ms에
화면으로 밀어넣기 1.6 ms이고, 같은 복사를 2D 엔진으로 하면 4.1 ms입니다. 캐시가
도는 쪽이 이미 더 빠릅니다.

그래도 훅을 남겨 둔 것은 구현이 올바르고 비용이 들지 않으며, 이 accelerant를 직접
부르는 쪽에서는 쓸 수 있기 때문입니다.

## 비디오 오버레이

이 칩에는 비디오 오버레이 엔진이 있고, 이 드라이버는 그것을 Haiku의 오버레이
훅으로 제공합니다. 엔진이 YUV(또는 RGB) 버퍼를 읽어 하드웨어로 확대·축소해
패널에 내보내므로, 동영상 재생기가 CPU로 색 변환이나 확대·축소를 하지 않아도
됩니다.

- 색 공간: `B_YCbCr422`는 1920x1088까지, `B_RGB32`는 960x1080까지입니다.
- 확대·축소: 확대는 제한이 없고, 축소는 축마다 4분의 1보다 조금 크게까지
  됩니다. 필터를 거칩니다.
- 컬러 키를 지원하므로 영상 위에 겹친 창이 영상을 가립니다.

버퍼는 시스템 RAM이고, 드라이버가 GPU 주소표(GTT)의 마지막 32 MB에 묶어
줍니다. 버퍼를 8개까지 동시에 열 수 있어 720p와 1080p 영상이 모두 들어갑니다.

이 드라이버의 예전 판은 이 칩에 오버레이가 없다고 적고, 대신 스프라이트
평면(RGB 전용, 1:1)을 내주었습니다. 그것은 틀린 설명이었습니다. 오버레이
엔진의 레지스터, 켜는 순서, 엔진에 필요한 디스플레이 FIFO 분할은 모두 Alex
(ishad0w)가 만든 GMA 500/600의 공개 드라이버와 문서인
[Poulsback](https://github.com/ishad0w/poulsback)에서 왔습니다. 레지스터
이미지를 만드는 `src/overlay_regs.c`는 Poulsback의 코드이며 MIT 라이선스를
따릅니다.

응용 프로그램은 RenkuOS 커밋 `e021492944`(2026-12-18)부터 이 버퍼에 쓸 수
있습니다. 그 전의 Haiku 오버레이 경로는 앱에 app_server 쪽의 버퍼 주소를
넘겨서, 앱이 버퍼에 그릴 수 없었습니다.

## 이 드라이버가 하지 않는 일

- **3D 가속은 없습니다.** SGX535의 3D·셰이더·2D 쪽 문서는 이제 Poulsback이
  공개했지만, 이 드라이버는 아직 3D 엔진을 쓰지 않습니다.
- **모드 설정을 하지 않습니다.** BIOS가 세운 모드를 그대로 둡니다. 대상 기기는
  어차피 패널 해상도가 고정입니다.
- **DPMS는 "켜짐"만 보고합니다.**

## AI 사용 고지

이 드라이버의 일부는 AI 코딩 도구(Anthropic Claude)의 도움을 받아 개발했습니다.
모든 코드는 작성자가 검토하고 테스트했습니다.

## 라이선스

MIT. `src/overlay_regs.c`와 `src/overlay_regs.h`는 Poulsback에서 가져온 것이며
Poulsback의 MIT 저작권 고지를 그대로 담고 있습니다.
