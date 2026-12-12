# BUILD GUIDE

Use this file only for build and verification entry points.

## Linux fast verification
```bash
cmake -S . -B build-linux-test -G Ninja
cmake --build build-linux-test
ctest --test-dir build-linux-test --output-on-failure
```

## Windows builds (native Windows)
```bash
scripts\\build-win.cmd
scripts\\build-winui.cmd
```

## Windows tests (native Windows)
```powershell
ctest --test-dir build-win -C RelWithDebInfo --parallel 3 --output-on-failure --timeout 600 --no-tests=error
```

## Windows builds from WSL
```bash
bash scripts/build-win-from-wsl.sh
bash scripts/build-winui-from-wsl.sh
```

## Packaging
```bash
python scripts/package.py --build-dir build-win --no-pdb
```

## Release gate
```bash
bash scripts/verify_release_gate.sh
```

Release decisions use the local verification commands in this file as the source of truth.
GitHub Actions is optional/reference only. Run `.github/workflows/winui-headless-smoke.yml` manually if you need the separate WinUI headless smoke workflow.
