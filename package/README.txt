MGPU Link
=========

그래픽카드 두 장으로 게임을 돌립니다.
  - 렌더 카드: 게임을 그립니다.
  - 출력 카드: 프레임 생성을 하고 화면에 내보냅니다.

MGPU Bridge를 바탕으로 만든 수정판입니다(라이선스 파일 참고).

※ 안티치트가 있는 온라인 게임에서는 쓰지 마세요.


1. 먼저 맞춰 둘 것
------------------
- NVIDIA 그래픽카드 2장, Windows 10/11, DirectX 12 게임
- 모니터(TV)는 출력 카드에 연결합니다.
- Windows 설정 > 디스플레이 > 그래픽에서 게임이 렌더 카드를 쓰도록 지정합니다.
- 게임 옵션은 이렇게 둡니다.
    DLSS(업스케일)   켜기      움직임 정보를 여기서 받습니다.
    프레임 생성      끄기      프레임 생성은 출력 카드가 합니다.
    프레임 제한      가장 높게  실제 제한은 MGPU Link 패널에서 겁니다.


2. 설치 (순서대로)
------------------
① 압축 파일의 MGPU_Link 폴더 "안의 내용"을 게임 실행 파일(.exe)이 있는 폴더에 복사합니다.
   - MGPU_Link 폴더째 넣으면 동작하지 않습니다.
   - 런처 폴더가 아니라 실제 게임 exe가 있는 폴더입니다. 언리얼 엔진 게임은 보통 ...\Binaries\Win64 입니다.

② 게임에 ReShade를 설치합니다. 반드시 "with full add-on support" 버전이어야 합니다.
   설치 프로그램에서 게임 exe를 고르고 DirectX 10/11/12를 선택합니다. 게임 폴더에 dxgi.dll이 생깁니다.

③ 게임 폴더의 ReShade.ini를 메모장으로 열어 [GENERAL] 아래에 이 줄이 있는지 확인합니다. 다르면 이렇게 고칩니다.

       EffectSearchPaths=.\reshade-shaders\Shaders\**

   - EffectSearchPaths=.\ 처럼 되어 있으면 MGPU Link가 시작되지 않습니다.
   - ReShade.ini가 아직 없으면 게임을 한 번 켰다 끄면 생깁니다.

④ 게임 폴더의 dxgi.dll을 mgpu_host 폴더에 복사합니다. (출력 쪽 ReShade)

⑤ 아래 파일을 구해서 넣습니다. 라이선스 때문에 이 압축 파일에는 들어 있지 않습니다.

   넣을 곳: mgpu_host\
       renodx-mfgunlock.addon64     MFG Unlock 애드온 (프레임 생성 담당)
       nvngx_dlss.dll
       nvngx_dlssg.dll

   넣을 곳: mgpu_host\MFGUnlock-Streamline\
       nvngx_dlss.dll               위와 같은 파일을 여기에도 넣습니다.
       nvngx_dlssg.dll              위와 같은 파일을 여기에도 넣습니다.
       sl.reflex.dll

   - nvngx 두 파일은 두 폴더 모두에 넣습니다(총 4개).
   - nvngx_dlssd.dll은 다른 파일입니다(레이 리컨스트럭션용). 헷갈리지 마세요.
   - nvngx 두 파일과 sl.reflex.dll은 DLSS 프레임 생성을 지원하는 게임 폴더에 있습니다.
     예) Cyberpunk 2077\bin\x64
     언리얼 엔진 게임은 Engine\Plugins 아래에 들어 있는 경우가 많습니다.

⑥ 게임을 실행합니다. 출력 프로그램(mgpu_host.exe)은 자동으로 켜집니다.
   Home 키를 누르면 패널이 열립니다. ReShade 메뉴 키는 기본값(Home) 그대로 두세요.


3. 프레임 생성과 배수
---------------------
- 프레임 생성은 mgpu_host 폴더의 MFG Unlock이 합니다. 게임 안의 프레임 생성과는 별개입니다.
- 배수는 패널의 MFG Unlock 탭에서 정합니다.
    "게임"으로 두면 2배입니다. 여기서 "게임"은 출력 프로그램을 뜻해서, 실제 게임의 설정과 무관하게 기본값 2배가 됩니다.
    3배, 4배를 쓰려면 숫자를 직접 고르세요.
- 다이내믹 배수를 쓸 때는 게임 프레임 제한을 "고정"이나 "제한 없음"으로 두세요.
  "자동"과 함께 쓰면 배수가 계속 올라가고 게임 fps가 내려갑니다.


4. 패널 (Home 키)
-----------------
[게임 프레임 제한]
  - 자동: 게임을 "주사율 ÷ 배수"에 맞춥니다. 권장. (120Hz에서 3배면 약 38.5fps)
  - 고정: 게임 fps를 직접 정합니다.
  - 제한 없음: 게임을 묶지 않습니다.
  - 메뉴 게임 fps: 메뉴와 로딩 화면에서만 쓰는 값입니다.
    메뉴에서 방향키나 휠이 계속 눌린 것처럼 움직이면 올리세요. (기본 180)
  - 디스플레이 주사율을 넘지 않기: 일찍 온 프레임을 잠깐 붙잡아 테어링을 막습니다.
    "고정"으로 여유 있게 묶었다면 꺼도 됩니다.

[HUD 잔상 줄이기]
  - HUD 없는 화면도 프레임 생성에 넘기기 (다음 실행부터 적용)
    켜면 생성된 프레임에서도 HUD가 또렷합니다. 대신 지연이 조금 늡니다(4K에서 4~5ms 측정).
    지원: 붉은사막, 사이버펑크 2077
  - [실험적 기능] HUD 레이어 자동 감지 (다음 실행부터 적용)
    위 두 게임이 아닌 게임에서 HUD를 찾아 넘깁니다. 화면이 이상하면 끄세요.
  - HUD 주변 그림자까지 포함: 조준선이나 HUD 옆에 어두운 줄이 끌려 다닐 때만 켜세요.

[마우스]
  - 마우스가 왼쪽 위 구석으로 튀면 원래 자리로 되돌리기 (기본 켜짐)

[화면 표시(OSD)]
  - 화면 FPS, 프레임 시간, 게임 FPS, 지연 시간


5. NVIDIA 앱 설정
-----------------
- 오버레이: 충돌하면 끄세요.
- DLSS 모델 프리셋 오버라이드(K, L 등): 게임에 평소처럼 써도 됩니다. (제다이 서바이버에서 확인)
- 프레임 생성 오버라이드: 건드리지 마세요. "응용 프로그램 설정"으로 둡니다.


6. 다른 애드온을 같이 쓸 때
---------------------------
- 게임 화면을 바꾸는 애드온(예: RenoDX의 HDR)은 게임 폴더에 넣습니다.
- 출력 카드에서 돌릴 애드온(MFG Unlock, RenoDX의 DLSS 5)은 mgpu_host 폴더에 넣습니다.
- RenoDX의 DLSS 5를 출력 카드에서 쓰려면
    nvngx_dlssnr.dll을 mgpu_host 폴더에 넣고,
    패널에서 "게임 전용 RenoDX 애드온의 DLSS 5를 이 카드에서 실행"을 켭니다.


7. 문제 해결
------------
- 게임은 켜지는데 달라진 게 없음 (출력 프로그램이 안 뜸)
    1) 게임 폴더 ReShade.ini의 EffectSearchPaths를 확인하세요. (2번의 ③)
    2) ReShade가 애드온 지원 버전인지 확인하세요.
       게임 폴더 ReShade.log에 "nvngx.dll_mgpu_link.addon64" 줄이 있어야 합니다.
    3) 게임 옵션에서 DLSS가 켜져 있는지 확인하세요.

- 화면은 나오는데 Home을 눌러도 패널이 안 열림
    mgpu_host 폴더에 dxgi.dll이 없는 경우입니다. (2번의 ④)
    mgpu_host\mgpu_host.log에 "ReShade: NOT there"라고 나옵니다.

- 프레임 생성이 안 됨 (게임 fps 그대로 나옴)
    1) mgpu_host와 MFGUnlock-Streamline에 파일 6개가 다 있는지 확인하세요. (2번의 ⑤)
       mgpu_host.log에 "DLSS SR available=0"이 나오면 nvngx 파일 위치가 틀린 것입니다.
    2) mgpu_host\ReShade.ini의 아래 두 줄은 지우면 안 됩니다. 없으면 추가하세요.
           [ADDON]
           LoadFromDllMain=renodx-mfgunlock.addon64

- 2배로만 나옴
    MFG Unlock 탭의 배수가 "게임"이면 2배입니다. 숫자를 직접 고르세요. (3번)

- 로그인 창 같은 팝업이 안 보임
    게임이 따로 띄우는 창이 앞에 오면 출력 화면이 잠깐 비켜납니다.
    그래도 안 보이면 Alt+Tab을 한 번 눌렀다 돌아오세요.

- 게임 시작 때 마우스가 왼쪽 위로 튐
    자동으로 원래 자리로 되돌립니다. 패널의 [마우스]에서 끌 수 있습니다.

- 로그
    게임 폴더\ReShade.log, mgpu_host\mgpu_host.log
    mgpu.ini에 HostSlLog=1을 넣으면 NVIDIA 로그(sl.log, nvngx_*.log)도 남깁니다.
    로그에는 PC의 폴더 경로가 들어 있으니 공유할 때 주의하세요.


8. 확인한 환경
--------------
붉은사막, 사이버펑크 2077, 스타워즈 제다이: 서바이버 (RTX 50 시리즈 2장, 4K 120Hz HDR)
다른 게임, 120Hz를 넘는 모니터, HDR이 아닌 화면은 충분히 확인하지 못했습니다.


9. 제거
-------
게임 폴더에서 아래를 지우면 됩니다.
  nvngx.dll_mgpu_link.addon64, mgpu.ini, gpu1.ini, ReShade2.ini, ReShadePreset.ini,
  reshade-shaders\Shaders\mgpu_depth_tap.fx, mgpu_host\ 폴더 전체, 라이선스 파일들
게임 쪽 ReShade도 지우려면 ReShade 설치 프로그램에서 제거(Uninstall)하세요.


10. 라이선스
------------
  MGPU_Link_LICENSE.txt          MGPU Link (MIT)
  MGPU_Bridge_LICENSE.txt        MGPU Bridge
  MGPU_Bridge_THIRD_PARTY.md     MGPU Bridge가 쓰는 외부 구성 요소
  NVIDIA_Streamline_LICENSE.txt  NVIDIA Streamline
NVIDIA, GeForce, RTX, DLSS는 NVIDIA Corporation의 상표입니다.
ReShade, MFG Unlock, RenoDX 및 각 게임은 해당 제작자의 것이며, 이 패키지와 별개입니다.
