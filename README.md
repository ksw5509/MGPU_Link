# MGPU Link

**English summary.** MGPU Link runs a game on two NVIDIA graphics cards: one renders the game, the other does frame generation and drives the display. It is an unofficial modified version of [MGPU Bridge](https://github.com/maohgad-web/Neural-coprocessor) by Marcelo Guibout (MIT). The game-side part is a ReShade add-on; the display-side part is a small separate program (`mgpu_host.exe`) in which other ReShade add-ons — such as MFG Unlock — can run on the second card. The panel and this README are in Korean. Use at your own risk; this project is not affiliated with NVIDIA, ReShade, or any game.

---

그래픽카드 두 장으로 게임을 돌리는 ReShade 애드온입니다.

- **렌더 카드**는 게임만 그립니다.
- **출력 카드**는 프레임 생성(DLSS-G)을 맡고 화면에 내보냅니다.

렌더 카드가 프레임 생성에 힘을 쓰지 않으므로 게임 fps가 오르고, 프레임 생성은 출력 카드에서 따로 처리됩니다.

## 원본과의 관계

MGPU Link는 Marcelo Guibout의 [MGPU Bridge](https://github.com/maohgad-web/Neural-coprocessor)(MIT 라이선스)를 바탕으로 만든 **비공식 수정판**입니다. 원작자가 만들거나 지원하는 것이 아닙니다. 문제가 생기면 원본 저장소가 아니라 이 저장소에 알려 주세요.

MGPU Link에서 바꾸거나 더한 것은 다음과 같습니다.

- **출력 프로그램 분리**: 출력 카드 쪽 작업을 게임 프로세스 밖의 별도 프로그램 `mgpu_host.exe`가 맡습니다.
- **프레임 생성은 다른 애드온에 맡김**: 출력 프로그램에 붙는 애드온(MFG Unlock)이 프레임 생성을 수행합니다. 출력 프로그램 폴더에 넣은 다른 애드온(예: RenoDX의 DLSS 5)도 출력 카드에서 동작합니다.
- **HUD 잔상 줄이기**: HUD 없는 화면이나 HUD 레이어를 프레임 생성에 넘깁니다.
- **메뉴 화면 처리**: 메뉴와 로딩 화면에서도 프레임 생성이 이어집니다(메뉴에서는 최대 180fps로 자동 제한).
- **패널**: 한국어이고, 게임 쪽과 출력 쪽 설정을 Home 키 하나로 엽니다.

원본의 기능 중 MGPU Link에서 쓰지 않는 것도 있습니다. 원본의 기능이 필요하면 원본을 쓰세요.

HUD 없는 화면을 넘긴다는 아이디어는 davidm71의 [Atomic MGPU Bridge](https://github.com/davidm71/Atomic-MGPU-Bridge)에서 얻었습니다. 구현은 따로 했고 코드는 가져오지 않았습니다.

## 확인한 게임

| 게임 | 프레임 생성 | HUD 처리 |
|---|---|---|
| 붉은사막 (Crimson Desert) | 됨 | HUD를 얹기 전 화면 사용 |
| 사이버펑크 2077 | 됨 | HUD 레이어 사용 |
| 스타워즈 제다이: 서바이버 | 됨 | 실험적 자동 감지로 HUD 레이어 사용 |

DirectX 12, DLSS를 지원하는 게임이면 프레임 생성은 될 가능성이 있습니다. HUD 처리는 게임마다 구조가 달라서, 위 두 게임 외에는 실험적 자동 감지에 의존합니다.

개발과 시험은 RTX 50 시리즈 두 장, 4K 120Hz HDR 화면에서 했습니다. 다른 구성은 확인하지 못했습니다.

## 내려받기

[Releases](../../releases)에서 `MGPU_Link.zip`을 받으세요. 설치 방법은 압축 파일 안의 `README.txt`에 있고, 같은 파일이 이 저장소의 [`package/README.txt`](package/README.txt)에도 있습니다.

### 따로 준비할 것

라이선스 때문에 아래 파일은 함께 배포하지 않습니다. 준비 방법은 `README.txt`에 적혀 있습니다.

- **ReShade** (애드온 지원 버전): 게임과 `mgpu_host` 두 곳에 필요
- **MFG Unlock** 애드온 (`renodx-mfgunlock.addon64`): 출력 카드에서 프레임 생성을 켜는 애드온
- **NVIDIA DLSS 파일** (`nvngx_dlss.dll`, `nvngx_dlssg.dll`)과 **Reflex 파일** (`sl.reflex.dll`): DLSS 프레임 생성을 지원하는 게임 폴더에서 복사
- (선택) RenoDX의 DLSS 5를 쓸 때는 `nvngx_dlssnr.dll`

### 필요한 환경

- Windows 10/11, DirectX 12 게임
- NVIDIA 그래픽카드 2장. 모니터는 출력 카드에 연결하고, Windows 그래픽 설정에서 게임이 렌더 카드를 쓰도록 지정
- 게임 옵션에서 DLSS 켜기 (움직임 정보를 여기서 받습니다)

## 사용법

게임 중 **Home** 키로 패널을 엽니다.

- **게임 프레임 제한**: 자동(주사율 ÷ 프레임 생성 배수), 고정, 제한 없음. 메뉴 화면은 최대 180fps로 자동 제한됩니다.
- **프레임 생성**: 게임의 실제 카메라 정보 사용, 메뉴·로딩 화면에서도 프레임 생성
- **HUD 잔상 줄이기**: HUD 없는 화면도 프레임 생성에 넘기기, [실험적] HUD 레이어 자동 감지, HUD 주변 그림자까지 포함
- **화면 표시(OSD)**: 화면 fps, 게임 fps, 지연 시간

각 항목의 자세한 설명과 문제 해결 방법은 [`package/README.txt`](package/README.txt)를 보세요.

## 구조

```
게임 (렌더 카드)                         mgpu_host.exe (출력 카드)
  ReShade + MGPU Link 애드온   ──────▶    ReShade + MFG Unlock 등
  완성 화면, 깊이, 움직임 정보,    공유      대리 DLSS 호출 → 프레임 생성
  카메라, HUD 정보를 복사         텍스처     → 화면 출력, OSD, 패널
```

- 애드온은 게임이 DLSS에 넘기는 깊이와 움직임 정보를 받아, 완성 화면과 함께 출력 카드의 공유 텍스처로 복사합니다.
- 출력 프로그램은 그 입력으로 DLSS를 한 번 대신 호출합니다. 이 호출에 MFG Unlock이 붙어 프레임 생성을 수행합니다.
- 두 프로그램 사이의 약속은 [`addon/src/host_link_proto.h`](addon/src/host_link_proto.h)에 있습니다.

## 소스에서 빌드

필요한 것: Visual Studio 2022 (C++ 데스크톱 개발), CMake, 인터넷 연결.

1. 이 저장소를 내려받습니다.
2. `get_ngx_headers.bat`을 실행합니다. NVIDIA NGX 헤더를 `addon\ext\ngx`에 받습니다.
   - NGX 헤더는 NVIDIA의 것이라 이 저장소에 넣지 않았습니다. 공개 저장소 [NVIDIA/DLSS](https://github.com/NVIDIA/DLSS)의 커밋 `a291cc7d2cc642a51566f3dfd5376f635cd1b284`에서 `include` 폴더의 헤더만 받습니다.
   - 직접 받으려면 그 커밋의 `include\*.h`를 `addon\ext\ngx\`에 넣으면 됩니다.
3. `build.bat`을 실행합니다. 애드온과 출력 프로그램을 차례로 빌드합니다.
   - 처음 빌드할 때 Dear ImGui 헤더 두 개와 SafetyHook을 내려받습니다(버전 고정, 해시 확인).
   - 결과물은 `addon\build\mgpu_bridge.addon64`, `host\build\mgpu_host.exe`입니다.

`build.bat`은 빌드가 끝나면 **한 단계 위 폴더**를 게임 폴더로 보고 결과물을 설치합니다(`..\nvngx.dll_mgpu_link.addon64`, `..\mgpu_host\mgpu_host.exe`). 저장소를 게임 실행 파일 폴더 안에 두고 쓰는 것을 전제로 한 동작입니다. 다른 위치에서 빌드했다면 결과물을 직접 복사하세요.

실행에 필요한 설정 파일과 셰이더는 [`package/`](package/)에 있습니다.

### 폴더

| 폴더 | 내용 |
|---|---|
| `addon/` | 게임 쪽 애드온. MGPU Bridge의 소스에 MGPU Link의 변경을 더한 것 |
| `addon/ext/reshade/` | ReShade 애드온 API 헤더 (crosire/reshade `18deaa52`, BSD-3-Clause OR MIT) |
| `host/` | 출력 프로그램 `mgpu_host.exe` |
| `package/` | 배포 압축 파일에 들어가는 설정 파일, 셰이더, 설치 안내 |

애드온의 빌드 산출물 이름(`mgpu_bridge`)과 소스 안의 주석 다수는 원본의 것을 그대로 두었습니다. `addon/src`에는 MGPU Link에서 쓰지 않는 원본의 기능도 남아 있습니다.

## 알려진 한계

- NVIDIA 그래픽카드 두 장 구성에서만 확인했습니다.
- HUD 레이어 자동 감지는 실험적 기능입니다. HUD를 별도 레이어에 그리지 않는 게임에서는 찾지 못합니다.
- 일부 게임(예: 제다이 서바이버)에서는 게임의 카메라 정보를 받지 못해 프레임 생성이 화면에서 추정합니다.
- 화면을 한 번 더 복사해 넘기는 구조라, 그래픽카드 한 장으로 프레임 생성을 쓸 때와 지연 특성이 다릅니다.

## 주의

- ReShade와 애드온은 게임 프로세스에 들어가 동작합니다. **안티치트가 있는 온라인 게임에서는 쓰지 마세요.** 제재를 받을 수 있습니다.
- 이 프로젝트는 NVIDIA, ReShade, MFG Unlock, RenoDX, 각 게임의 제작사와 관계가 없습니다.
- 소프트웨어는 있는 그대로 제공되며 어떤 보증도 없습니다.

## 라이선스

[MIT](LICENSE). 원본 MGPU Bridge의 저작권 표시를 함께 담고 있습니다.

함께 쓰인 외부 구성 요소와 크레딧은 [`NOTICE.md`](NOTICE.md)에, 원본이 쓰는 구성 요소의 라이선스 전문은 [`addon/THIRD_PARTY.md`](addon/THIRD_PARTY.md)에 있습니다.

NVIDIA, GeForce, RTX, DLSS, Reflex, Streamline은 NVIDIA Corporation의 상표입니다. 게임 이름은 각 권리자의 상표이며 설명 목적으로만 썼습니다.
