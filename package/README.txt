MGPU Link
=========

그래픽카드 두 장으로 게임을 돌립니다.
  - 렌더 카드: 게임을 그립니다.
  - 출력 카드: 프레임 생성(DLSS-G)을 맡고 화면에 내보냅니다.
렌더 카드는 게임만 그리면 되므로 게임 fps가 오르고, 출력 카드는 프레임 생성을 따로 처리합니다.

MGPU Link는 MGPU Bridge를 바탕으로 만든 수정판입니다(라이선스 파일 참고).


1. 필요한 것
------------
- Windows 10/11, DirectX 12 게임
- NVIDIA 그래픽카드 2장
  - 모니터(TV)는 출력 카드에 연결합니다.
  - Windows 설정 > 디스플레이 > 그래픽에서 게임이 렌더 카드를 쓰도록 지정합니다.
- DLSS를 지원하는 게임 (게임 옵션에서 DLSS를 켜야 움직임 정보를 받을 수 있습니다)
- ReShade (애드온 지원 버전, 6.8 이상 권장)
- 아래 "2. 따로 준비할 파일"


2. 따로 준비할 파일 (이 압축 파일에는 들어 있지 않습니다)
---------------------------------------------------------
(0) ReShade (애드온 지원 버전, "with full add-on support")
    ReShade 공식 사이트에서 받습니다. 일반 버전은 애드온(.addon64)을 불러오지 못합니다.
    게임 쪽과 출력 쪽(mgpu_host) 두 곳에 필요합니다.
      ① 게임: ReShade 설치 프로그램으로 게임 실행 파일(.exe)을 골라 DirectX 10/11/12로 설치합니다.
         설치 중 셰이더(효과) 선택 화면은 건너뛰어도 됩니다. 게임 폴더에 dxgi.dll이 생깁니다.
      ② 출력 쪽: ①에서 게임 폴더에 생긴 dxgi.dll을 mgpu_host 폴더에 그대로 복사합니다.
         (ReShade는 설치라고 해도 이 파일을 복사하는 것이라, 복사만으로 똑같이 동작합니다.)
         또는 ReShade 설치 프로그램에서 mgpu_host\mgpu_host.exe를 직접 골라(찾아보기) DirectX 10/11/12로 설치해도 됩니다.
    mgpu_host\ReShade.ini는 이 패키지에 들어 있습니다. 그 안의 아래 두 줄(MFG Unlock을 먼저 불러오는 설정)은
    지우지 마세요. 설치 프로그램을 써서 ini가 새로 만들어졌다면 이 두 줄이 있는지 확인하고, 없으면 추가하세요.
        [ADDON]
        LoadFromDllMain=renodx-mfgunlock.addon64

    게임 폴더에 이미 다른 도구의 dxgi.dll(OptiScaler, Special K 등)이 있으면
    ReShade 설치 프로그램이 묻는 대로 따로 백업하거나, ReShade를 다른 이름(예: d3d12.dll)으로 설치하세요.
    이때도 ②는 dxgi.dll이라는 이름으로 mgpu_host에 넣으면 됩니다.

(1) MFG Unlock 애드온: renodx-mfgunlock.addon64
    출력 카드에서 프레임 생성을 켜는 애드온입니다. 받아서 mgpu_host 폴더에 넣으세요.
    없으면 화면은 나오지만 프레임 생성이 되지 않습니다.

(2) NVIDIA DLSS 파일: nvngx_dlss.dll, nvngx_dlssg.dll
    DLSS를 지원하는 게임 폴더에서 찾아 아래 두 곳에 각각 복사하세요.
      - mgpu_host\
      - mgpu_host\MFGUnlock-Streamline\
    없으면 출력 프로그램 로그(mgpu_host.log)에 "DLSS SR available=0"이 나오고 프레임 생성이 되지 않습니다.

(3) NVIDIA Reflex 파일: sl.reflex.dll
    DLSS 프레임 생성을 지원하는 게임 폴더에서 찾아 아래에 복사하세요.
      - mgpu_host\MFGUnlock-Streamline\
    없으면 프레임 생성이 켜지지 않습니다.

    (2)·(3)의 파일을 찾기 쉬운 곳 (예)
      - Cyberpunk 2077\bin\x64\        nvngx_dlss.dll, nvngx_dlssg.dll, sl.reflex.dll 모두 있음
      - 언리얼 엔진 게임은 실행 파일 폴더가 아니라 Engine\Plugins\ 아래에 들어 있는 경우가 많습니다.
    NVIDIA 라이선스 때문에 이 파일들은 함께 배포하지 않습니다.

(4) [선택] RenoDX의 DLSS 5 애드온을 쓸 경우: nvngx_dlssnr.dll
    RenoDX DLSS 5 애드온(renodx-dlss.addon64, 게임 전용 RenoDX의 DLSS 5 기능 등)을 쓰려면
    nvngx_dlssnr.dll도 mgpu_host 폴더에 넣어야 합니다.
      - mgpu_host\nvngx_dlssnr.dll
    RenoDX 애드온 자체는 해당 애드온의 안내대로 설치하세요.
    패널에서 "게임 전용 RenoDX 애드온의 DLSS 5를 이 카드에서 실행"을 켜면 DLSS 5가 출력 카드에서 돌아갑니다.
    DLSS 5를 쓰지 않으면 필요 없습니다.


3. 설치
-------
1) 압축 파일 안의 MGPU_Link 폴더를 열고, 그 "안의 내용"을 게임 실행 파일(.exe)이 있는 폴더에 복사합니다.
   (MGPU_Link 폴더째 넣으면 동작하지 않습니다.)
   예) Cyberpunk 2077\bin\x64\
       Crimson Desert\bin64\
2) "2. 따로 준비할 파일"을 준비합니다. ReShade는 ①게임에 설치하고 ②그 dxgi.dll을 mgpu_host에 복사합니다.
3) 게임을 실행합니다. 출력 프로그램(mgpu_host.exe)은 자동으로 켜집니다.
   ReShade 메뉴 키는 기본값(Home) 그대로 두세요. MGPU Link 패널도 Home 키로 열립니다.

폴더 구성
  게임 폴더\
    dxgi.dll, ReShade.ini        ReShade (게임 쪽)  ← 직접 설치
    nvngx.dll_mgpu_link.addon64  MGPU Link 애드온 (게임 쪽)
    mgpu.ini                     설정 파일 (패널에서 바꾸면 자동 저장)
    reshade-shaders\             깊이 정보용 셰이더
    mgpu_host\
      mgpu_host.exe              출력 프로그램 (출력 카드)
      dxgi.dll                   ReShade (출력 쪽)  ← 게임 폴더의 dxgi.dll을 복사
      ReShade.ini                출력 쪽 ReShade 설정 (포함, LoadFromDllMain 설정 들어 있음)
      renodx-mfgunlock.addon64   ← 직접 넣기
      nvngx_dlss.dll             ← 직접 넣기
      nvngx_dlssg.dll            ← 직접 넣기
      nvngx_dlssnr.dll           ← [선택] RenoDX DLSS 5를 쓸 때만 직접 넣기
      MFGUnlock-Streamline\      Streamline 파일 (+ nvngx 두 파일, sl.reflex.dll 직접 넣기)

MGPU Link 외의 게임용 애드온(예: RenoDX)은 게임 폴더에,
출력 쪽에서 돌아야 하는 애드온은 mgpu_host 폴더에 넣으세요.


4. 사용법
---------
Home 키: MGPU Link 패널 열기/닫기 (게임 중 아무 때나)

[게임 프레임 제한]
  - 자동 (주사율 ÷ 프레임 생성 배수): 권장. 120Hz에서 x3이면 게임을 약 38.5fps로 맞춥니다.
  - 고정: 원하는 게임 fps를 직접 정합니다.
  - 제한 없음: 게임을 묶지 않습니다.
  - 메뉴 게임 fps (0 = 제한 없음): 메뉴와 로딩 화면에서만 쓰는 값입니다.
    메뉴에서 방향키·휠이 계속 눌린 것처럼 움직이거나 세이브 목록이 느리면 올리고,
    메뉴 화면 fps가 낮으면 내리세요. (기본 180)
  - 디스플레이 주사율을 넘지 않기 / 화면 최대 fps / 수직동기화: 화면 출력 간격 조절

[프레임 생성]
  - 게임의 실제 카메라 정보 사용: 게임이 알려 주는 카메라로 중간 프레임을 만듭니다.
  - 메뉴, 로딩 화면에서도 프레임 생성: 움직임 정보가 없는 화면에서도 프레임을 만듭니다.

[HUD 잔상 줄이기]
  - HUD 없는 화면도 프레임 생성에 넘기기: HUD를 프레임 생성에 따로 알려 줍니다.
      붉은사막: HUD를 얹기 전 화면을 사용
      사이버펑크 2077: HUD 레이어를 사용
  - [실험적 기능] HUD 레이어 자동 감지 (다음 실행부터)
      위 두 게임이 아닌 게임에서 HUD를 별도 레이어에 그리는 경우 자동으로 찾아 넘깁니다.
      (예: 제다이 서바이버에서 확인) 화면이 끊기거나 HUD 주변이 이상하면 끄세요.
  - HUD 주변 그림자까지 포함 (HUD 레이어 방식)
      조준선이나 HUD 옆에 어두운 줄이 끌려 다니는 게임에서만 켜세요. (기본 꺼짐, 바로 적용)
      HUD 주변 2픽셀까지 HUD로 넘깁니다. 사이버펑크 2077과 자동 감지로 찾은 게임에 적용됩니다.

[화면 표시(OSD)]
  - 화면 FPS, 프레임 시간, 게임 FPS, 지연 시간 표시와 크기


5. 문제 해결
------------
- 게임이 켜져도 출력 프로그램이 안 뜸 / 패널이 안 열림
    게임 폴더의 ReShade가 애드온 지원 버전인지 확인하세요.
    게임 폴더 ReShade.log에 "nvngx.dll_mgpu_link.addon64" 로딩 줄이 있어야 합니다.
- 프레임 생성이 안 됨
    mgpu_host 폴더에 dxgi.dll(ReShade 애드온 지원 버전)이 있는지, mgpu_host\ReShade.ini에 LoadFromDllMain 두 줄이 있는지 확인하세요.
    mgpu_host\mgpu_host.log 를 열어 확인하세요.
      "DLSS SR available=0"    → nvngx_dlss.dll, nvngx_dlssg.dll 위치 확인 (2번 항목)
      "no Streamline ... loaded" → renodx-mfgunlock.addon64 위치 확인
    mgpu_host\MFGUnlock-Streamline 안에 sl.reflex.dll, nvngx_dlssg.dll이 있는지 확인하세요.
    게임 옵션에서 DLSS가 켜져 있는지도 확인하세요.
- 게임 시작 때 마우스가 좌측 상단으로 튐
    자동으로 원래 위치로 되돌립니다. 끄려면 mgpu.ini에 PtrRestore=0
- 진단용 로그가 더 필요할 때
    mgpu.ini에 HostSlLog=1 을 넣으면 Streamline/NVIDIA 로그(sl.log, nvngx_*.log)를 남깁니다.
    (기본은 남기지 않습니다. 로그에는 PC의 폴더 경로가 들어 있으니 공유할 때 주의하세요.)
- HUD 처리를 완전히 끄기
    패널에서 "HUD 없는 화면도 프레임 생성에 넘기기"를 끄면 다음 실행부터 보내지 않습니다.


6. 제거
-------
게임 폴더에서 아래를 지우면 됩니다.
  nvngx.dll_mgpu_link.addon64, mgpu.ini, gpu1.ini, ReShade2.ini, ReShadePreset.ini,
  reshade-shaders\Shaders\mgpu_depth_tap.fx, mgpu_host\ 폴더 전체, 라이선스 파일들
게임 쪽 ReShade도 지우려면 ReShade 설치 프로그램에서 제거(Uninstall)하세요.


7. 라이선스
-----------
  MGPU_Link_LICENSE.txt          MGPU Link (MIT)
  MGPU_Bridge_LICENSE.txt        MGPU Bridge
  MGPU_Bridge_THIRD_PARTY.md     MGPU Bridge가 쓰는 외부 구성 요소
  NVIDIA_Streamline_LICENSE.txt  NVIDIA Streamline
NVIDIA, GeForce, RTX, DLSS는 NVIDIA Corporation의 상표입니다.
ReShade, MFG Unlock, RenoDX 및 각 게임은 해당 제작자의 것이며, 이 패키지와 별개입니다.
