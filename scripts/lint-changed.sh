#!/usr/bin/env bash
# Run the CI format and lint checks on files changed since the base branch.
# Usage: scripts/lint-changed.sh [base-ref]   (default: origin/main)
# Requires a completed build, for compile_commands.json and generated headers.

set -euo pipefail
cd "$(git rev-parse --show-toplevel)"

preset=unixlike-clang-debug
build_dir="$PWD/out/build/$preset"
merge_base=$(git merge-base "${1:-origin/main}" HEAD)

if [[ ! -f "$build_dir/compile_commands.json" ]]; then
  echo "No compile_commands.json in $build_dir; build first" >&2
  exit 1
fi

changed_files() {
  {
    git diff --name-only --diff-filter=d "$merge_base" -- "$@"
    git ls-files --others --exclude-standard -- "$@"
  } | sort -u
}

# Headers are not in compile_commands.json, so lint the generated validation source
# if there is one, and otherwise the sources that include the header directly.
sources_covering_header() {
  local header=$1
  local validation_sources
  validation_sources=$(find "$build_dir/lib" -path "*/header_validation/$header.cpp")
  if [[ -n "$validation_sources" ]]; then
    echo "$validation_sources"
    return
  fi
  local include_name=${header##*/include/}
  local including_sources
  including_sources=$(git grep --untracked -lF -e "<$include_name>" -e "\"$include_name\"" -- '*.cpp' || true)
  if [[ -z "$including_sources" ]]; then
    echo "WARNING: no source covers $header; clang-tidy will not check it" >&2
    return
  fi
  while read -r source; do echo "$PWD/$source"; done <<< "$including_sources"
}

mapfile -t cpp_files < <(changed_files '*.cpp' '*.hpp' '*.h')
mapfile -t rust_files < <(changed_files '*.rs')
status=0

if (( ${#cpp_files[@]} > 0 )); then
  echo "Checking format of ${#cpp_files[@]} C++ files"
  clang-format --dry-run --Werror "${cpp_files[@]}" || status=1

  mapfile -t tidy_sources < <(
    for file in "${cpp_files[@]}"; do
      case "$file" in
        *.cpp) echo "$PWD/$file" ;;
        *) sources_covering_header "$file" ;;
      esac
    done | sort -u
  )
  if (( ${#tidy_sources[@]} > 0 )); then
    echo "Running clang-tidy on ${#tidy_sources[@]} sources"
    # run-clang-tidy treats file arguments as regular expressions
    mapfile -t tidy_patterns < <(printf '%s\n' "${tidy_sources[@]}" | sed -E 's/[][\.+*?(){}|^$]/\\&/g; s/^/^/; s/$/$/')
    run-clang-tidy -quiet -j "${LINT_JOBS:-$(nproc)}" -p "$build_dir" -warnings-as-errors='*' \
      -extra-arg=-Wno-unknown-warning-option \
      -extra-arg=-Wno-ignored-optimization-argument \
      -extra-arg=-Wno-unused-command-line-argument \
      "${tidy_patterns[@]}" || status=1
  fi
fi

if (( ${#rust_files[@]} > 0 )); then
  cmake --build --preset="$preset" --target rust-fmt-check || status=1
  cmake --build --preset="$preset" --target rust-clippy || status=1
fi

exit "$status"
