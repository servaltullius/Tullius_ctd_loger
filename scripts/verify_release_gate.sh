#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
DEFAULT_REPO_ROOT="$(cd -- "${SCRIPT_DIR}/.." && pwd)"

REPO_ROOT="${1:-${DEFAULT_REPO_ROOT}}"
WIN_ROOT="${2:-${REPO_ROOT}}"
ZIP_PATH="${3:-}"
# Pick the first interpreter that actually runs. On Windows Git Bash,
# `python3` often resolves to the Microsoft Store app-execution alias, which
# only prints "Python" and exits 49 instead of running the script.
PYTHON_BIN=""
for _python_candidate in python3 python; do
  if command -v "${_python_candidate}" >/dev/null 2>&1 &&
     "${_python_candidate}" -c 'import sys' >/dev/null 2>&1; then
    PYTHON_BIN="$(command -v "${_python_candidate}")"
    break
  fi
done
NATIVE_CONFIGURATION="${SKYDIAG_RELEASE_CONFIG:-RelWithDebInfo}"

if [[ -z "${PYTHON_BIN}" ]]; then
  echo "python interpreter not found (python3/python required)"
  exit 1
fi

DEFAULT_RELEASE_ZIP_NAME="$({
  PYTHONPATH="${REPO_ROOT}/scripts" "${PYTHON_BIN}" - "${REPO_ROOT}" <<'PY'
from pathlib import Path
import sys

from release_contract import project_version, release_zip_name

root = Path(sys.argv[1])
print(release_zip_name("v" + project_version(root)))
PY
})"
DEFAULT_RELEASE_ZIP_NAME="${DEFAULT_RELEASE_ZIP_NAME%$'\r'}"

# Command substitutions, not readarray < <(...): set -e never sees a failed
# process substitution, and the empty list that came out of one let steps 2
# and 3 pass without checking anything.
REQUIRED_WINUI_BUILD_OUTPUTS_TEXT="$({
  PYTHONPATH="${REPO_ROOT}/scripts" "${PYTHON_BIN}" - <<'PY'
from release_contract import REQUIRED_WINUI_BUILD_OUTPUTS

for item in REQUIRED_WINUI_BUILD_OUTPUTS:
    print(item)
PY
})"
REQUIRED_ZIP_ENTRIES_TEXT="$({
  PYTHONPATH="${REPO_ROOT}/scripts" "${PYTHON_BIN}" - <<'PY'
from release_contract import REQUIRED_ZIP_ENTRIES

for item in REQUIRED_ZIP_ENTRIES:
    print(item)
PY
})"
if [[ -z "${REQUIRED_WINUI_BUILD_OUTPUTS_TEXT}" || -z "${REQUIRED_ZIP_ENTRIES_TEXT}" ]]; then
  echo "release_contract.py lists no required WinUI outputs or zip entries"
  exit 1
fi

readarray -t REQUIRED_WINUI_BUILD_OUTPUTS <<< "${REQUIRED_WINUI_BUILD_OUTPUTS_TEXT}"
for i in "${!REQUIRED_WINUI_BUILD_OUTPUTS[@]}"; do
  REQUIRED_WINUI_BUILD_OUTPUTS[$i]="${REQUIRED_WINUI_BUILD_OUTPUTS[$i]%$'\r'}"
done

OUTPUT_ROOT="$("${PYTHON_BIN}" -B "${REPO_ROOT}/scripts/build_root.py" "${WIN_ROOT}")"
OUTPUT_ROOT="${OUTPUT_ROOT%$'\r'}"
[[ -n "${OUTPUT_ROOT}" ]] || exit 1
if command -v cygpath >/dev/null 2>&1; then
  OUTPUT_ROOT="$(cygpath -u "${OUTPUT_ROOT}")"
fi
WINUI_BUILD_ROOT="${OUTPUT_ROOT}/build-winui"

readarray -t REQUIRED_ZIP_ENTRIES <<< "${REQUIRED_ZIP_ENTRIES_TEXT}"
for i in "${!REQUIRED_ZIP_ENTRIES[@]}"; do
  REQUIRED_ZIP_ENTRIES[$i]="${REQUIRED_ZIP_ENTRIES[$i]%$'\r'}"
done

NESTED_WINUI_REGEX="$({
  PYTHONPATH="${REPO_ROOT}/scripts" "${PYTHON_BIN}" - <<'PY'
from release_contract import nested_winui_path_regex

print(nested_winui_path_regex())
PY
})"
NESTED_WINUI_REGEX="${NESTED_WINUI_REGEX%$'\r'}"

if [[ -z "${ZIP_PATH}" ]]; then
  ZIP_PATH="${OUTPUT_ROOT}/dist/${DEFAULT_RELEASE_ZIP_NAME}"
fi

if [[ -n "${ZIP_PATH}" ]] && command -v cygpath >/dev/null 2>&1 && [[ "${ZIP_PATH}" =~ ^[A-Za-z]:\\ ]]; then
  ZIP_PATH="$(cygpath -u "${ZIP_PATH}")"
fi

if [[ -z "${ZIP_PATH}" || ! -f "${ZIP_PATH}" ]]; then
  echo "missing exact release zip: ${ZIP_PATH}"
  exit 1
fi

hash_of() {
  sha256sum "$1" | cut -d' ' -f1
}

assert_synced() {
  local left="$1"
  local right="$2"
  local label="$3"
  local left_hash
  local right_hash

  left_hash="$(hash_of "${left}")"
  right_hash="$(hash_of "${right}")"

  echo "  - ${label}"
  echo "    repo=${left_hash}"
  echo "    win =${right_hash}"

  if [[ "${left_hash}" != "${right_hash}" ]]; then
    echo "hash mismatch: ${label}"
    exit 1
  fi
}

echo "[gate] repo=${REPO_ROOT}"
echo "[gate] win=${WIN_ROOT}"
echo "[gate] zip=${ZIP_PATH}"

echo "[gate] 1/8 source and release-script sync hashes"
if [[ "${REPO_ROOT}" == "${WIN_ROOT}" ]]; then
  echo "  - same root path; sync hash comparison skipped"
else
  sync_files=(
    "CMakeLists.txt"
    "cmake/SkyrimDiagPluginInfo.cpp.in"
    "cmake/SkyrimDiagVersion.cmake"
    "cmake/SkyrimDiagVersion.rc.in"
    "plugin/CMakeLists.txt"
    "helper/CMakeLists.txt"
    "dump_tool/CMakeLists.txt"
    "dump_tool_winui/SkyrimDiagDumpToolWinUI.csproj"
    "dump_tool_winui/app.manifest.in"
    "scripts/build-path.cmd"
    "scripts/build_root.py"
    "scripts/build-win.cmd"
    "scripts/build-winui.cmd"
    "scripts/generate_winui_manifest.py"
    "scripts/package.py"
    "scripts/release_contract.py"
    "scripts/smoke_release_zip.py"
    "scripts/verify_release_zip.py"
    "scripts/write_analyzer_build.py"
    "scripts/write_build_provenance.py"
    "scripts/analyze_bucket_quality.py"
    "scripts/candidate_rows.py"
    "scripts/verify_release_gate.sh"
    "tests/CMakeLists.txt"
    "tests/minidump_fixture_writer.cpp"
  )
  for rel in "${sync_files[@]}"; do
    assert_synced "${REPO_ROOT}/${rel}" "${WIN_ROOT}/${rel}" "${rel}"
  done
fi

echo "[gate] 2/8 required WinUI files"
for asset in "${REQUIRED_WINUI_BUILD_OUTPUTS[@]}"; do
  f="${WINUI_BUILD_ROOT}/${asset}"
  [[ -f "${f}" ]] || { echo "missing: ${f}"; exit 1; }
done

echo "[gate] 3/8 required zip entries"
# grep reads a here-string, not a pipe: grep -q stops at its first match, the
# writer then dies of SIGPIPE, and under pipefail the pipeline fails. Here
# that reported an entry as missing; in step 5 it passed a nested path.
entries="$("${PYTHON_BIN}" - "${ZIP_PATH}" <<'PY'
import sys
import zipfile

# Write UTF-8 and LF directly, regardless of Windows stdout settings.
with zipfile.ZipFile(sys.argv[1]) as archive:
    for name in archive.namelist():
        sys.stdout.buffer.write(name.encode("utf-8") + b"\n")
PY
)"
for p in "${REQUIRED_ZIP_ENTRIES[@]}"; do
  grep -Fxq -- "${p}" <<< "${entries}" || { echo "missing zip entry: ${p}"; exit 1; }
done

echo "[gate] 4/8 size guard"
ls -lh "${ZIP_PATH}"
size_bytes="$(stat -c%s "${ZIP_PATH}")"
if (( size_bytes > 100 * 1024 * 1024 )); then
  echo "zip too large: ${size_bytes} bytes (>100MB)"
  exit 1
fi

echo "[gate] 5/8 nested path guard"
nested_status=0
grep -Eq -- "${NESTED_WINUI_REGEX}" <<< "${entries}" || nested_status=$?
if (( nested_status == 0 )); then
  echo "nested winui output detected in zip"
  exit 1
elif (( nested_status != 1 )); then
  echo "nested path check failed: grep exit ${nested_status}"
  exit 1
fi

echo "[gate] 6/8 version, x64, binary metadata, and provenance"
verify_args=(
  "${REPO_ROOT}/scripts/verify_release_zip.py"
  --repo-root "${REPO_ROOT}"
  --zip "${ZIP_PATH}"
  --build-dir "${OUTPUT_ROOT}/build-win"
  --winui-dir "${WINUI_BUILD_ROOT}"
  --config "${NATIVE_CONFIGURATION}"
)
if [[ "${SKYDIAG_REQUIRE_CLEAN_PROVENANCE:-0}" == "1" ]]; then
  verify_args+=(--require-clean)
fi
"${PYTHON_BIN}" "${verify_args[@]}"

echo "[gate] 7/8 packaged top-level WinUI launcher smoke"
if "${PYTHON_BIN}" -c 'import os, sys; sys.exit(0 if os.name == "nt" else 1)'; then
  "${PYTHON_BIN}" "${REPO_ROOT}/scripts/smoke_release_zip.py" \
    --repo-root "${REPO_ROOT}" \
    --zip "${ZIP_PATH}" \
    --build-dir "${OUTPUT_ROOT}/build-win" \
    --config "${NATIVE_CONFIGURATION}"
elif command -v python.exe >/dev/null 2>&1 && command -v wslpath >/dev/null 2>&1; then
  WIN_ROOT_NATIVE="$(wslpath -w "${WIN_ROOT}")"
  OUTPUT_ROOT_NATIVE="$(wslpath -w "${OUTPUT_ROOT}")"
  ZIP_PATH_NATIVE="$(wslpath -w "${ZIP_PATH}")"
  python.exe "${WIN_ROOT_NATIVE}\\scripts\\smoke_release_zip.py" \
    --repo-root "${WIN_ROOT_NATIVE}" \
    --zip "${ZIP_PATH_NATIVE}" \
    --build-dir "${OUTPUT_ROOT_NATIVE}\\build-win" \
    --config "${NATIVE_CONFIGURATION}"
else
  echo "native Windows Python is required for packaged WinUI smoke"
  exit 1
fi

echo "[gate] 8/8 reviewed-corpus analysis quality (candidate ranking; the quick answer is scored by accuracy_benchmark.py)"

# This step measures accuracy against reviewed real incidents. Hand-authored
# fixtures cannot substitute for that, so without a real corpus the honest report
# is "not measured" -- never a pass. Behavior regressions are covered separately
# by skydiag_quality_corpus_gate_tests in ctest, which is a different claim:
# "the analyzer still decides what it was designed to decide", not "the analyzer
# is accurate on real crashes".
QUALITY_CORPUS="${SKYDIAG_QUALITY_CORPUS:-}"
if [[ -n "${QUALITY_CORPUS}" ]]; then
  # An external corpus has unknown characteristics, so every threshold must be
  # stated explicitly.
  quality_vars=(
    SKYDIAG_QUALITY_MIN_GROUND_TRUTH
    SKYDIAG_QUALITY_MIN_HIGH_CONFIDENCE_PREDICTIONS
    SKYDIAG_QUALITY_MIN_TOP1_ACCURACY
    SKYDIAG_QUALITY_MIN_TOP3_RECALL
    SKYDIAG_QUALITY_MIN_HIGH_CONFIDENCE_PRECISION
    SKYDIAG_QUALITY_MAX_ABSTENTION_RATE
  )
  for name in "${quality_vars[@]}"; do
    if [[ -z "$(printenv "${name}" || true)" ]]; then
      echo "quality corpus is configured but required threshold is missing: ${name}"
      exit 1
    fi
  done
  echo "  - corpus=${QUALITY_CORPUS} (external, thresholds from environment)"
  QUALITY_REPORT="${SKYDIAG_QUALITY_REPORT:-${OUTPUT_ROOT}/build/analysis-quality.json}"
  mkdir -p "$(dirname "${QUALITY_REPORT}")"
  "${PYTHON_BIN}" "${REPO_ROOT}/scripts/analyze_bucket_quality.py" \
    --root "${QUALITY_CORPUS}" \
    --require-current-incidents \
    --out-json "${QUALITY_REPORT}" \
    --min-ground-truth "${SKYDIAG_QUALITY_MIN_GROUND_TRUTH}" \
    --min-high-confidence-predictions "${SKYDIAG_QUALITY_MIN_HIGH_CONFIDENCE_PREDICTIONS}" \
    --min-top1-accuracy "${SKYDIAG_QUALITY_MIN_TOP1_ACCURACY}" \
    --min-top3-recall "${SKYDIAG_QUALITY_MIN_TOP3_RECALL}" \
    --min-high-confidence-precision "${SKYDIAG_QUALITY_MIN_HIGH_CONFIDENCE_PRECISION}" \
    --max-abstention-rate "${SKYDIAG_QUALITY_MAX_ABSTENTION_RATE}"
else
  echo "  - SKIPPED (not measured; SKYDIAG_QUALITY_CORPUS is not set)"
  echo "    Attribution accuracy on real incidents is unverified for this release."
  echo "    See tests/data/quality_corpus/README.md to configure a reviewed corpus."
  echo "    (Behavior regressions are covered separately by skydiag_quality_corpus_gate_tests.)"
fi

echo "[gate] OK"
