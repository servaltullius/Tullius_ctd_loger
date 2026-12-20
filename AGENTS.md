# BUILD GUIDE

Use this file only for build and verification entry points.

Run from the source root. `scripts/build_root.py` locates the output directory shared by Windows and WSL. Use its build-win, build-winui and dist subdirectories, never stale copies in the checkout. For another checkout of the same name, set a distinct absolute `SKYDIAG_BUILD_ROOT` before building.

## Linux fast verification
```bash
out="$(python3 scripts/build_root.py)/build-linux-test"
cmake -S . -B "$out" -G Ninja
cmake --build "$out"
ctest --test-dir "$out" --output-on-failure --no-tests=error
```

## Windows builds (native Windows)
```bash
scripts\\build-win.cmd
scripts\\build-winui.cmd
```

## Windows tests (native Windows)
```powershell
$build = Join-Path (python scripts/build_root.py) 'build-win'
$ctest = (Select-String -LiteralPath "$build\CMakeCache.txt" -Pattern '^CMAKE_CTEST_COMMAND:INTERNAL=').Line.Split('=', 2)[1]
& $ctest --test-dir "$build" -C RelWithDebInfo --parallel 3 --output-on-failure --timeout 600 --no-tests=error
```

## Windows builds from WSL
```bash
bash scripts/build-win-from-wsl.sh
bash scripts/build-winui-from-wsl.sh
```

## Packaging
```bash
python scripts/package.py --no-pdb
```

## Release gate
```bash
bash scripts/verify_release_gate.sh
```

Release decisions use the local verification commands in this file as the source of truth.
GitHub Actions is optional/reference only. Run `.github/workflows/winui-headless-smoke.yml` manually if you need the separate WinUI headless smoke workflow.

## 검증 근거 찾기

- 공개판 정보는 `CHANGELOG.md`, 로컬 빌드 검증은 `build-verification/<회차>/README.md`, 실제 설치 대조는 해당 회차의 `deployment/README.md`를 확인한다. 로컬 자료가 없으면 확인 가능한 범위만 보고한다. 버전이 같아도 패키지 해시와 소스·분석기 식별값을 대조한다.
- 사건 자료 재사용 검사는 `docs/adr/0048-capture-identity-and-reuse.md`의 대조 조건으로 검증한다. 파일명이나 시각만으로 다른 사건을 묶으면 잘못된 분석이 재사용될 수 있다.
- 뷰어 검증은 `docs/MO2_WINUI_SMOKE_TEST_CHECKLIST.md`와 실제 실행 기록을 대조한다. 자동 검사, 직접 조작, 실제 사고 자료 검증을 구분한다. 회차 보고서에 재현 조건, 실패한 검사와 이유, 재시험 조건 및 남은 확인 항목을 남긴다.
