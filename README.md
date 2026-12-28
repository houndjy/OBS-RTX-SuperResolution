# OBS Super Resolution (RTX / GTX / Apple Silicon)

> **원본 출처 (Upstream Fork Attribution)**  
> 이 저장소는 **[Ben Jolley](https://github.com/Bemjo)** 님의 **[Bemjo/OBS-RTX-SuperResolution](https://github.com/Bemjo/OBS-RTX-SuperResolution)** (v1.2, GPL-2.0)을 포크(Fork)하여 확장·현대화한 프로젝트입니다.
>
> **v2.x 개발 주체 (AI Development Disclosure)**  
> v2.0~v2.5의 **치명적 버그 수정, 네이티브 D3D11 RTX VSR/TrueHDR 백엔드, FSRCNNX 16ch/8ch & ArtCNN C4F16 실시간 신경망 업스케일러, 카메라 사전 노이즈 억제(Bilateral Pre-Denoise), 전 백엔드 공통 2-반경 RCAS + 로컬 명료도(Clarity), 지각적 sRGB 디테일 부스트(0~200%)·SSimSuperRes 역투영·YCbCr 피부톤 보호 마스크·원클릭 프리셋, 간소화 2단 UI(기본 7개 + 고급 3그룹)·성능순 엔진 정렬, 4K 1080p 사전 경계 통계·5-tap Catmull-Rom·Zero-RT Fused Enhance 경량화, GTX용 Edge-Adaptive + RCAS 셰이더, macOS Apple Silicon(M1~M5) MetalFX 백엔드, OBS 33 대응, 실시간 전/후 비교 분할선·진단 뷰 및 GitHub Actions 멀티플랫폼 자동 빌드/릴리즈 파이프라인**은 **Google DeepMind의 Antigravity AI 에이전트**가 설계·구현·검증했습니다.

---

## 주요 기능 (Features)

하나의 OBS 비디오 필터로 **Windows NVIDIA (RTX & GTX)** 및 **macOS Apple Silicon (M1~M5)**을 모두 지원합니다.

| 플랫폼 / GPU | 지원 백엔드 | 외부 SDK 필요 여부 | 특징 |
|---|---|---|---|
| **Windows NVIDIA RTX** (20/30/40/50) | **Maxine AI Super Resolution** (TensorRT) | Video Effects SDK (`v0.7.6+` 권장) | 상시 TensorRT AI 업스케일 (`1.33x~4x`, Weak/Strong), AI Artifact Reduction 전처리 지원 |
| **Windows NVIDIA RTX** (20/30/40/50) | **Native D3D11 RTX VSR + TrueHDR** | **불필요** (드라이버 내장) | 임의 해상도(1080p/1440p/4K/커스텀), SDR 4:4:4 BGRA 직결, 실시간 AI SDR→HDR10(PQ), AI 활성 여부 자동 검증 |
| **Windows & macOS 공용** (RTX / GTX / Apple M) | **FSRCNNX 16ch / 8ch & ArtCNN C4F16 (CNN)** | **불필요** | `FSRCNNX 16ch`(카메라 실사 자연스러움 기본 권장), `ArtCNN C4F16`(고선명 엣지 복원), `FSRCNNX 8ch`(저부하) + 카메라 사전 노이즈 억제 + 전 백엔드 공통 2-반경 RCAS·로컬 명료도·0~200% 디테일 부스트·원본 3×3 오버슈트 리미터·YCbCr 피부톤 보호·원클릭 프리셋 |
| **Windows NVIDIA GTX** (10/16) & 범용 | **Edge-Adaptive + RCAS 셰이더** | **불필요** | Tensor Core 없이 GTX 10/16 시리즈에서도 60fps 초고속 동작, 경계 방향 적응형 업샘플링 + 노이즈 억제 RCAS 샤프닝 |
| **macOS Apple Silicon** (M1~M5) | **Apple MetalFX (`MTLFXSpatialScaler`)** | **불필요** (macOS 13+ 기본 내장) | 통합 메모리(UMA) 기반 초저지연 공간 업스케일, OBS Metal 렌더러 직접 지원 + OpenGL 렌더러 `IOSurface` Zero-Copy 브리지 |

### 원본(Bemjo v1.2) 대비 주요 개선 및 버그 수정
* **Maxine `SuperRes` 단독 실행 `1/255` 스케일 누락 버그 수정** (AR 전처리 없이 SR만 실행 시 정규화가 빠지던 치명적 버그 교정 — RTX 3080 실기 검증 완료)
* **VRAM 중복 할당/누수 제거** (`NvCVImage_Create` + `NvCVImage_Alloc` 중복 호출 및 D3D11 래핑 시 불필요한 VRAM 할당 제거, AR 단독 모드 staging 버퍼 할당)
* **렌더 중 Use-After-Free 크래시 제거** 및 OBS `render_filter_bypass`로 인한 출력 해상도 무시·중복 렌더링 문제 해결 (`gs_draw_sprite` 직접 출력)
* **알파 채널(투명도) 유지** (웹캠 크로마키, 브라우저 오버레이 등 지원) 및 HDR/sRGB 감마 정합성 교정
* **실시간 전/후 비교 분할선 (`Before / After`, 0~100%)** 슬라이더 추가
* **OBS Studio 33 (`LIBOBS_API_VER 33.0.3`) 정식 대응** + 한국어(`ko-KR`) / 영어(`en-US`) UI 지원

---

## 설치 방법 (Installation)

[**Releases** 페이지](../../releases)에서 운영체제에 맞는 최신 파일을 다운로드하세요.

### Windows (OBS Studio 33 x64)
1. `OBS-RTX-SuperResolution-*-windows-x64-obs33.zip` 압축 해제
2. OBS Studio를 완전히 종료한 뒤, 압축을 푼 `obs-plugins`와 `data` 폴더를 OBS 설치 경로(기본 `C:\Program Files\obs-studio\`)에 덮어쓰기
   * *(또는 OBS 33 신규 플러그인 경로 `C:\ProgramData\obs-studio\plugins\rtx-superresolution\` 구조로 설치)*
3. **Maxine AI Super Resolution / AR**을 사용하려면 [NVIDIA Broadcast SDK Resources](https://www.nvidia.com/en-us/geforce/broadcasting/broadcast-sdk/resources/)에서 GPU 세대에 맞는 **Video Effects Redistributable (`v0.7.6+`)**를 설치하세요.
4. **Native D3D11 RTX VSR / TrueHDR**을 사용하려면 **NVIDIA 앱 → 시스템 → 비디오**에서 *초고해상도(Super Resolution)* 및 *HDR*을 켜고 OBS를 재시작하세요.

### macOS Apple Silicon (M1 / M2 / M3 / M4 / M5, OBS Studio 33 arm64)
#### 방법 1: `.pkg` 설치 파일 사용 (권장 — 터미널 명령어 불필요)
1. `OBS-RTX-SuperResolution-*-macos-arm64-obs33.pkg` 다운로드
2. 미서명 오픈소스 설치 파일이므로 **파일 우클릭 → 열기** *(macOS Sequoia 15+에서는 실패 창 닫기 후 `시스템 설정 → 개인정보 보호 및 보안 → 그래도 열기`)*로 설치 마법사를 실행하세요.
3. 설치가 끝나면 `/Library/Application Support/obs-studio/plugins/`에 자동 설치되며(기존 수동 설치 구버전도 자동 정리), 터미널 명령어 없이 OBS를 실행해 **필터 → `Super Resolution (RTX / GTX / Apple Silicon)`**을 바로 사용할 수 있습니다.

#### 방법 2: `.zip` 수동 설치
1. `OBS-RTX-SuperResolution-*-macos-arm64-obs33.zip` 압축 해제 후 `rtx-superresolution.plugin`을 `~/Library/Application Support/obs-studio/plugins/`에 복사
2. 최초 1회 격리 속성 해제:
   ```bash
   xattr -dr com.apple.quarantine "~/Library/Application Support/obs-studio/plugins/rtx-superresolution.plugin"
   ```

---

## 라이선스 및 출처 (License & Credits)

* **License**: GNU General Public License v2.0 or later / v3.0 compatible ([LICENSE](LICENSE), 상세 감사: [docs/licensing.md](docs/licensing.md))
* **Original Upstream Author**: Ben Jolley — [Bemjo/OBS-RTX-SuperResolution](https://github.com/Bemjo/OBS-RTX-SuperResolution) (GPL-2.0)
* **FSRCNNX Pretrained Neural Weights (`FSRCNNX_x2_8-0-4-1`, `FSRCNNX_x2_16-0-4-1`)**: Copyright © 2017-2021 igv — [igv/FSRCNN-TensorFlow](https://github.com/igv/FSRCNN-TensorFlow) (LGPL-3.0-or-later)
* **ArtCNN Pretrained Neural Weights (`ArtCNN_C4F16`)**: Copyright © 2024 Joao Chrisostomo, Kacper Michajlow — [Artoriuz/ArtCNN](https://github.com/Artoriuz/ArtCNN) (MIT License)
* **NVIDIA Maxine Video Effects SDK**: Not bundled or redistributed; dynamically loaded at runtime only when installed separately by the user via NVIDIA's official redistributable
* **v2.x Architecture, Modernization, Cross-Platform Backends (D3D11 VSR/TrueHDR, FSRCNNX CNN, GTX Shader, Apple Silicon MetalFX) & CI/CD**: Created by **Antigravity (Google DeepMind AI Assistant)**
