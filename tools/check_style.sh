#!/usr/bin/env bash
# Local style + hygiene gate for justGODOT.
#
# Runs the checks CI enforces, skipping optional tools that are not installed
# so the script stays usable on a fresh macOS or Linux checkout:
#   1. repository hygiene (python3 tools/check_hygiene.py)
#   2. clang-format --dry-run --Werror on C++ sources (if clang-format exists)
#   3. gdlint on GDScript (if gdtoolkit is installed)
#
# Usage: tools/check_style.sh
# Exit status: 0 when every available check passes, 1 otherwise.
set -u

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT" || exit 2

status=0

echo "== hygiene =="
python3 tools/check_hygiene.py || status=1

echo "== clang-format (C++ only) =="
cpp_files=()
while IFS= read -r file; do
  cpp_files+=("$file")
done < <(
  find src tests/cpp -type f \
    \( -name '*.cpp' -o -name '*.cc' -o -name '*.cxx' -o -name '*.hpp' -o -name '*.hh' -o -name '*.h' \) \
    2>/dev/null | sort
)

if [ "${#cpp_files[@]}" -eq 0 ]; then
  echo "skip: no C++ sources found"
elif ! command -v clang-format >/dev/null 2>&1; then
  echo "skip: clang-format not installed (reference version: 18)"
else
  echo "clang-format: $(clang-format --version)"
  if ! clang-format --dry-run --Werror "${cpp_files[@]}"; then
    echo "clang-format reported issues; run: clang-format -i <files>"
    status=1
  fi
fi

echo "== gdlint (GDScript) =="
gd_files=()
while IFS= read -r file; do
  gd_files+=("$file")
done < <(find godot -type f -name '*.gd' -not -path 'godot/.godot/*' 2>/dev/null | sort)

if [ "${#gd_files[@]}" -eq 0 ]; then
  echo "skip: no GDScript files found"
elif ! command -v gdlint >/dev/null 2>&1; then
  echo "skip: gdlint not installed (pip install \"setuptools<81\" \"gdtoolkit==4.3.3\")"
else
  if ! gdlint godot; then
    status=1
  fi
fi

exit "$status"
