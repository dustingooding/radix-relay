#!/usr/bin/env bash
# Prepare a new Paseo worktree by reusing the main checkout's environment and Rust build output

set -euo pipefail

preset=unixlike-clang-debug
source_checkout="${PASEO_SOURCE_CHECKOUT_PATH:?must point to the main checkout}"

clone_build_output() {
  local relative_path="out/build/$1"
  if [[ ! -d "$source_checkout/$relative_path" || -e "$relative_path" ]]; then
    return
  fi
  echo "Cloning $relative_path"
  mkdir -p "$(dirname "$relative_path")"
  cp -a --reflink=auto "$source_checkout/$relative_path" "$relative_path"
}

# Sourcing the main .envrc shares its Python venv, so the shared pre-commit hook
# never points at a venv that disappears with this worktree.
write_envrc() {
  if [[ -e .envrc ]]; then
    return
  fi
  cat > .envrc <<ENVRC
source_env "$source_checkout"
export CCACHE_BASEDIR="\$PWD"
ENVRC
}

warn_about_missing_caches() {
  # shellcheck disable=SC2016
  direnv exec . bash -c '
    command -v ccache > /dev/null || echo "WARNING: ccache not found; every C++ file will be recompiled" >&2
    [[ -n "${CPM_SOURCE_CACHE:-}" ]] || echo "WARNING: CPM_SOURCE_CACHE is unset; dependencies will be downloaded again" >&2
  '
}

clone_build_output rust
clone_build_output "$preset/cargo"
write_envrc
direnv allow .
warn_about_missing_caches

# clang-tidy cannot be cached by ccache; scripts/lint-changed.sh runs it on changed files instead.
direnv exec . cmake --preset="$preset" \
  -Dradix_relay_ENABLE_CLANG_TIDY=OFF \
  -Dradix_relay_ENABLE_IPO=OFF \
  -Dradix_relay_BUILD_FUZZ_TESTS=OFF
