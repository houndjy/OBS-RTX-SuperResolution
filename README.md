# OBS Super Resolution (RTX / GTX / Apple Silicon)

> **원본 출처 (Upstream Fork Attribution)**  
> 이 저장소는 **[Ben Jolley](https://github.com/Bemjo)** 님의 **[Bemjo/OBS-RTX-SuperResolution](https://github.com/Bemjo/OBS-RTX-SuperResolution)** (v1.2, GPL-2.0)을 포크(Fork)하여 확장·현대화한 프로젝트입니다.
>
> **v2.x 개발 주체 (AI Development Disclosure)**  
> v2.0~v2.1의 **치명적 버그 수정, 네이티브 D3D11 RTX VSR/TrueHDR 백엔드, GTX용 Edge-Adaptive + RCAS 셰이더, macOS Apple Silicon(M1~M5) MetalFX 백엔드, OBS 33 대응, 실시간 전/후 비교 분할선 및 GitHub Actions 멀티플랫폼 자동 빌드/릴리즈 파이프라인**은 **Google DeepMind의 Antigravity AI 에이전트**가 설계·구현·검증했습니다.

---

## 주요 기능 (Features)

하나의 OBS 비디오 필터로 **Windows NVIDIA (RTX & GTX)** 및 **macOS Apple Silicon (M1~M5)**을 모두 지원합니다.

| 플랫폼 / GPU | 지원 백엔드 | 외부 SDK 필요 여부 | 특징 |
|---|---|---|---|
| **Windows NVIDIA RTX** (20/30/40/50) | **Maxine AI Super Resolution** (TensorRT) | Video Effects SDK (`v0.7.6+` 권장) | 상시 TensorRT AI 업스케일 (`1.33x~4x`, Weak/Strong), AI Artifact Reduction 전처리 지원 |
| **Windows NVIDIA RTX** (20/30/40/50) | **Native D3D11 RTX VSR + TrueHDR** | **불필요** (드라이버 내장) | 임의 해상도(1080p/1440p/4K/커스텀), 실시간 AI SDR→HDR10(PQ), 내부 `BGRA→NV12` 변환 및 AI 활성 여부 자동 검증 |
| **Windows NVIDIA GTX** (10/16) & 범용 | **Edge-Adaptive + RCAS 셰이더** | **불필요** | Tensor Core 없이 GTX 10/16 시리즈에서도 60fps 초고속 동작, 경계 방향 적응형 업샘플링 + 안티 링잉 샤프닝 |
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
1. `OBS-RTX-SuperResolution-*-macos-arm64-obs33.zip` 압축 해제
2. `rtx-superresolution.plugin` 번들을 아래 경로에 복사:
   ```bash
   ~/Library/Application Support/obs-studio/plugins/
   ```
3. 미서명(ad-hoc) 오픈소스 빌드이므로 최초 1회 macOS Gatekeeper 격리 속성을 해제해 주세요:
   ```bash
   xattr -dr com.apple.quarantine "~/Library/Application Support/obs-studio/plugins/rtx-superresolution.plugin"
   ```
4. OBS를 실행하고 소스의 **필터 → `Super Resolution (RTX / GTX / Apple Silicon)`**을 추가하면 **Apple MetalFX**가 자동으로 기본 선택됩니다.

---

## 라이선스 및 출처 (License & Credits)

* **License**: GNU General Public License v2.0 ([LICENSE](LICENSE))
* **Original Upstream Author**: Ben Jolley — [Bemjo/OBS-RTX-SuperResolution](https://github.com/Bemjo/OBS-RTX-SuperResolution)
* **v2.x Architecture, Modernization, Cross-Platform Backends (D3D11 VSR/TrueHDR, GTX Shader, Apple Silicon MetalFX) & CI/CD**: Created by **Antigravity (Google DeepMind AI Assistant)**
