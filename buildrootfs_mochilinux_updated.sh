#!/usr/bin/env bash
# =============================================================================
#  MochiLinux Cross-Compilation Toolchain & Bootable Live ISO Builder
#  Builds: Linux 7.1.3, glibc 2.43, GCC 16.1.0, Binutils 2.46.1, Bash 5.3,
#          Coreutils 9.11, Readline 8.3, Ncurses 6.6, Inetutils 2.7,
#          sed 4.9, gawk 5.4.0, m4 1.4.21, diffutils 3.12, findutils 4.10.0, grep 3.12
#          + PID-1 /init + Bootable Hybrid BIOS/UEFI Live ISO
# =============================================================================
set -Eeuo pipefail
trap 'rc=$?; echo -e "\n${RED:-}[✗]${RESET:-} Build failed at line ${LINENO} (exit ${rc})." >&2; if [[ -n "${BUILD_DIR:-}" && -d "${BUILD_DIR}" ]]; then latest_log="$(find "${BUILD_DIR}" -type f -name "*.log" -printf "%T@ %p\n" 2>/dev/null | sort -nr | head -n 1 | cut -d" " -f2-)"; if [[ -n "${latest_log:-}" && -f "${latest_log}" ]]; then echo "=== Tail of ${latest_log} ===" >&2; tail -n 60 "${latest_log}" >&2; fi; fi' ERR

# ─── Colors ──────────────────────────────────────────────────────────────────
RED='\033[0;31m'; GREEN='\033[0;32m'; YELLOW='\033[1;33m'
CYAN='\033[0;36m'; BOLD='\033[1m'; RESET='\033[0m'

log()  { echo -e "${GREEN}[+]${RESET} $*"; }
info() { echo -e "${CYAN}[i]${RESET} $*"; }
warn() { echo -e "${YELLOW}[!]${RESET} $*"; }
die()  { echo -e "${RED}[✗]${RESET} $*" >&2; exit 1; }
step() { echo -e "\n${BOLD}${CYAN}══════════════════════════════════════════${RESET}"; \
         echo -e "${BOLD}${CYAN}  $*${RESET}"; \
         echo -e "${BOLD}${CYAN}══════════════════════════════════════════${RESET}"; }

# ─── Target & Defaults ───────────────────────────────────────────────────────
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")" 2>/dev/null && pwd || echo "${PWD}")"
export TARGET="${TARGET:-$(uname -m)-mochilinux-linux-gnu}"
TARGET_ARCH="${TARGET%%-*}"
KERNEL_HDR_ARCH="${TARGET_ARCH}"
case "${TARGET_ARCH}" in
  x86_64|i386|i486|i586|i686) KERNEL_HDR_ARCH="x86" ;;
esac
KERNEL_BUILD_ARCH="${TARGET_ARCH}"
case "${TARGET_ARCH}" in
  i386|i486|i586|i686) KERNEL_BUILD_ARCH="i386" ;;
esac
GCC_ARCH_FLAGS=()
case "${TARGET_ARCH}" in
  i686) GCC_ARCH_FLAGS+=(--with-arch=i686) ;;
  i586) GCC_ARCH_FLAGS+=(--with-arch=i586) ;;
esac
DISTRO_NAME="${DISTRO_NAME:-MochiLinux}"
DISTRO_SLUG="${DISTRO_SLUG:-mochilinux}"
ISO_NAME="${ISO_NAME:-}"
if [[ -n "${ISO_NAME}" ]]; then
  ISO_VOLUME_ID="${ISO_VOLUME_ID:-$(printf '%s' "${ISO_NAME}" | tr '[:lower:]' '[:upper:]' | tr -cs 'A-Z0-9_' '_' | sed 's/^_//;s/_$//' | cut -c1-32)}"
else
  ISO_VOLUME_ID="${ISO_VOLUME_ID:-MOCHILINUX}"
fi

# Build tuning flags (override via environment variables)
HOST_CFLAGS="${HOST_CFLAGS:--O2 -pipe}"
HOST_CXXFLAGS="${HOST_CXXFLAGS:--O2 -pipe}"
TARGET_CFLAGS="${TARGET_CFLAGS:--O2 -pipe}"
TARGET_CXXFLAGS="${TARGET_CXXFLAGS:--O2 -pipe}"
USE_CCACHE="${USE_CCACHE:-1}"
ENABLE_LTO="${ENABLE_LTO:-0}"
KEEP_DEBUG="${KEEP_DEBUG:-0}"
BUILD_KERNEL="${BUILD_KERNEL:-0}"
BUILD_ISO="${BUILD_ISO:-1}"
BUILD_DESKTOP="${BUILD_DESKTOP:-1}"
INSTALL_FONTS="${INSTALL_FONTS:-1}"
CUSTOM_FONTS_DIR="${CUSTOM_FONTS_DIR:-}"
INSTALL_FIRMWARE="${INSTALL_FIRMWARE:-1}"
FIRMWARE_COMPRESS="${FIRMWARE_COMPRESS:-none}"
SKIP_DEPS="${SKIP_DEPS:-0}"
SKIP_TOOLCHAIN_TARBALL="${SKIP_TOOLCHAIN_TARBALL:-0}"
CLEAN_STAGE2="${CLEAN_STAGE2:-0}"
FORCE_GCC_PREREQS="${FORCE_GCC_PREREQS:-0}"
USERLAND_PARALLEL="${USERLAND_PARALLEL:-4}"
ISO_OUT_DIR="${ISO_OUT_DIR:-}"

# ─── RAM-aware Parallel Jobs ─────────────────────────────────────────────────
compute_safe_jobs() {
  local cpus
  cpus="$(nproc 2>/dev/null || echo 2)"
  if [[ -n "${JOBS:-}" ]]; then
    echo "${JOBS}"
    return
  fi
  if [[ -r /proc/meminfo ]]; then
    local mem_kb mem_mb ram_jobs
    mem_kb="$(awk '/^MemTotal:/ {print $2}' /proc/meminfo)"
    mem_mb=$(( mem_kb / 1024 ))
    # GCC C++ jobs without -g need ~1.5-1.8 GB peak RAM; cap jobs to prevent swap thrashing
    ram_jobs=$(( mem_mb / 1800 ))
    (( ram_jobs < 1 )) && ram_jobs=1
    if (( ram_jobs < cpus )); then
      echo "${ram_jobs}"
      return
    fi
  fi
  echo "${cpus}"
}

JOBS="$(compute_safe_jobs)"

# ─── Directory Layout ────────────────────────────────────────────────────────
setup_dirs() {
  DOWNLOAD_DIR="${PROJECT_DIR}/cache/distfiles"
  CCACHE_DIR="${PROJECT_DIR}/cache/ccache"
  SOURCES_DIR="${PROJECT_DIR}/sources"
  BUILD_DIR="${PROJECT_DIR}/build/${TARGET}"
  ARTIFACTS_DIR="${PROJECT_DIR}/artifacts"
  export SYSROOT="${ARTIFACTS_DIR}/rootfs"
  TOOLCHAIN_DIR="${ARTIFACTS_DIR}/toolchain"
  STAMPS_DIR="${PROJECT_DIR}/.stamps/${TARGET}"
  TIMINGS_FILE="${STAMPS_DIR}/timings.log"
}

prompt_project_dir() {
  if [[ -n "${PROJECT_DIR:-}" ]]; then
    PROJECT_DIR="${PROJECT_DIR/#\~/$HOME}"
    export PROJECT_DIR
    info "Project folder (from env): ${PROJECT_DIR}"
    return 0
  fi

  if [[ "${NONINTERACTIVE:-0}" == "1" ]] || [[ ! -t 0 && ! -e /dev/tty ]]; then
    export PROJECT_DIR="${HOME}/${DISTRO_NAME}"
    info "Non-interactive mode — project folder set to: ${PROJECT_DIR}"
    return 0
  fi

  echo -e "\n${BOLD}${CYAN}══════════════════════════════════════════${RESET}"
  echo -e "${BOLD}${CYAN}  Set Project Folder To?${RESET}"
  echo -e "${BOLD}${CYAN}══════════════════════════════════════════${RESET}"
  echo -e "  ${BOLD}1)${RESET} ${HOME}/${DISTRO_NAME}  ${CYAN}(default)${RESET}"
  echo -e "  ${BOLD}2)${RESET} ${PWD}"
  echo -e "  ${BOLD}3)${RESET} Custom path"
  echo ""
  read -rp "$(echo -e "${CYAN}?${RESET} Select option [1-3] (default: 1): ")" _choice </dev/tty
  case "${_choice}" in
    2)
      export PROJECT_DIR="${PWD}"
      ;;
    3)
      read -rp "$(echo -e "${CYAN}?${RESET} Enter custom path: ")" _custom </dev/tty
      _custom="${_custom/#\~/$HOME}"
      export PROJECT_DIR="${_custom:-${HOME}/${DISTRO_NAME}}"
      ;;
    *)
      export PROJECT_DIR="${HOME}/${DISTRO_NAME}"
      ;;
  esac
  info "Project folder set to: ${PROJECT_DIR}"
}

# ─── Versions ────────────────────────────────────────────────────────────────
VER_LINUX="7.1.3"
VER_GLIBC="2.43"
VER_GCC="16.1.0"
VER_BINUTILS="2.46.1"
VER_BASH="5.3"
VER_COREUTILS="9.11"
VER_READLINE="8.3"
VER_NCURSES="6.6"
VER_INETUTILS="2.7"
VER_SED="4.9"
VER_GAWK="5.4.0"
VER_M4="1.4.21"
VER_DIFFUTILS="3.12"
VER_FINDUTILS="4.10.0"
VER_GREP="3.12"
VER_FASTFETCH="2.72.0"
VER_LINUX_FIRMWARE="${VER_LINUX_FIRMWARE:-20261019}"

# ─── Rootfs Template & Source Mirrors ────────────────────────────────────────
ROOTFS_TEMPLATE_URL="${ROOTFS_TEMPLATE_URL:-https://cdn.mochilinux.org/mcrootfs.tar.xz}"

GNU_MIRROR="${GNU_MIRROR:-https://mirror.cyberbits.asia/gnu}"
KERNEL_MIRROR="${KERNEL_MIRROR:-https://cdn.kernel.org/pub/linux/kernel}"
FIRMWARE_MIRROR="${FIRMWARE_MIRROR:-https://cdn.kernel.org/pub/linux/kernel/firmware}"

GNU_FALLBACK_MIRRORS=(
  "https://ftpmirror.gnu.org/gnu"
  "https://mirrors.kernel.org/gnu"
  "https://ftp.jaist.ac.jp/pub/GNU"
  "https://mirrors.ustc.edu.cn/gnu"
  "https://mirrors.tuna.tsinghua.edu.cn/gnu"
)

declare -A URLS=(
  ["linux-${VER_LINUX}.tar.xz"]="${KERNEL_MIRROR}/v7.x/linux-${VER_LINUX}.tar.xz"
  ["glibc-${VER_GLIBC}.tar.xz"]="${GNU_MIRROR}/glibc/glibc-${VER_GLIBC}.tar.xz"
  ["gcc-${VER_GCC}.tar.xz"]="${GNU_MIRROR}/gcc/gcc-${VER_GCC}/gcc-${VER_GCC}.tar.xz"
  ["binutils-${VER_BINUTILS}.tar.xz"]="${GNU_MIRROR}/binutils/binutils-${VER_BINUTILS}.tar.xz"
  ["bash-${VER_BASH}.tar.gz"]="${GNU_MIRROR}/bash/bash-${VER_BASH}.tar.gz"
  ["coreutils-${VER_COREUTILS}.tar.xz"]="${GNU_MIRROR}/coreutils/coreutils-${VER_COREUTILS}.tar.xz"
  ["readline-${VER_READLINE}.tar.gz"]="${GNU_MIRROR}/readline/readline-${VER_READLINE}.tar.gz"
  ["ncurses-${VER_NCURSES}.tar.gz"]="${GNU_MIRROR}/ncurses/ncurses-${VER_NCURSES}.tar.gz"
  ["inetutils-${VER_INETUTILS}.tar.gz"]="${GNU_MIRROR}/inetutils/inetutils-${VER_INETUTILS}.tar.gz"
  ["sed-${VER_SED}.tar.xz"]="${GNU_MIRROR}/sed/sed-${VER_SED}.tar.xz"
  ["gawk-${VER_GAWK}.tar.xz"]="${GNU_MIRROR}/gawk/gawk-${VER_GAWK}.tar.xz"
  ["m4-${VER_M4}.tar.xz"]="${GNU_MIRROR}/m4/m4-${VER_M4}.tar.xz"
  ["diffutils-${VER_DIFFUTILS}.tar.xz"]="${GNU_MIRROR}/diffutils/diffutils-${VER_DIFFUTILS}.tar.xz"
  ["findutils-${VER_FINDUTILS}.tar.xz"]="${GNU_MIRROR}/findutils/findutils-${VER_FINDUTILS}.tar.xz"
  ["grep-${VER_GREP}.tar.xz"]="${GNU_MIRROR}/grep/grep-${VER_GREP}.tar.xz"
  ["fastfetch-${VER_FASTFETCH}.tar.gz"]="https://github.com/fastfetch-cli/fastfetch/archive/refs/tags/${VER_FASTFETCH}.tar.gz"
)
if [[ "${INSTALL_FIRMWARE}" == "1" ]]; then
  URLS["linux-firmware-${VER_LINUX_FIRMWARE}.tar.xz"]="${FIRMWARE_MIRROR}/linux-firmware-${VER_LINUX_FIRMWARE}.tar.xz"
fi

# ─── Helpers ─────────────────────────────────────────────────────────────────
need_cmd()  { command -v "$1" &>/dev/null || die "Required command not found: $1 — run step 2 (install deps) first."; }
is_done()   { [[ -f "${STAMPS_DIR}/$1.done" ]]; }
mark_done() { mkdir -p "${STAMPS_DIR}"; touch "${STAMPS_DIR}/$1.done"; }

setup_host_compilers() {
  HOST_CC="gcc"
  HOST_CXX="g++"
  if [[ "${USE_CCACHE}" == "1" ]] && command -v ccache &>/dev/null; then
    mkdir -p "${CCACHE_DIR}"
    export CCACHE_DIR
    export CCACHE_MAXSIZE="${CCACHE_MAXSIZE:-4G}"
    export CCACHE_COMPILERCHECK="content"
    HOST_CC="ccache gcc"
    HOST_CXX="ccache g++"
  fi
}

run_step() {
  local label="$1"
  shift
  local t0="${SECONDS}"
  "$@"
  local elapsed=$(( SECONDS - t0 ))
  mkdir -p "${STAMPS_DIR}"
  printf '%-26s %6ds\n' "${label}" "${elapsed}" >> "${TIMINGS_FILE}"
}

print_timings() {
  if [[ -f "${TIMINGS_FILE}" ]]; then
    step "Build Timing Summary"
    cat "${TIMINGS_FILE}"
  fi
}

has_host_gcc_math_libs() {
  printf '#include <gmp.h>\n#include <mpfr.h>\n#include <mpc.h>\n' | gcc -E - >/dev/null 2>&1
}

# =============================================================================
#  STEP 0 — Print banner & environment
# =============================================================================
banner() {
  echo -e "${BOLD}"
  cat << 'EOF'
  __  __            _     _        ___  ____
 |  \/  | ___   ___| |__ (_)___   / _ \/ ___|
 | |\/| |/ _ \ / __| '_ \| / __| | | | \___ \
 | |  | | (_) | (__| | | | \__ \ | |_| |___) |
 |_|  |_|\___/ \___|_| |_|_|___/  \___/|____/
  Toolchain & Live ISO Builder (Optimized)
EOF
  echo -e "${RESET}"
  info "TARGET     : ${TARGET}"
  info "PROJECT    : ${PROJECT_DIR}"
  info "SYSROOT    : ${SYSROOT}"
  info "TOOLS      : ${TOOLCHAIN_DIR}"
  info "JOBS       : ${JOBS} (nproc=$(nproc 2>/dev/null || echo '?'))"
  info "CFLAGS     : host='${HOST_CFLAGS}' target='${TARGET_CFLAGS}'"
  info "CCACHE     : ${USE_CCACHE} (${HOST_CC})"
  info "ENABLE_LTO : ${ENABLE_LTO} | BUILD_ISO: ${BUILD_ISO} | BUILD_KERNEL: ${BUILD_KERNEL}"
  info "GNU        : ${GNU_MIRROR}"
  info "KERNEL     : ${KERNEL_MIRROR}"
  echo ""
}

# =============================================================================
#  STEP 1 — Initialize Project Workspace
# =============================================================================
step_init_workspace() {
  step "STEP 1 — Initializing Project Workspace"
  mkdir -p "${PROJECT_DIR}" "${STAMPS_DIR}"
  : > "${TIMINGS_FILE}"
  cd "${PROJECT_DIR}"
  log "Workspace ready at: ${PROJECT_DIR}"
}

# =============================================================================
#  STEP 2 — Install Host Build Dependencies (pacman / apt / dnf)
# =============================================================================
step_install_deps() {
  step "STEP 2 — Installing host build dependencies"
  if [[ "${SKIP_DEPS}" == "1" ]]; then
    info "SKIP_DEPS=1 — skipping host package installation."
    setup_host_compilers
    return 0
  fi
  is_done "install-deps" && { info "Already done — skipping."; setup_host_compilers; return 0; }

  local SUDO=""
  if [[ "${EUID}" -ne 0 ]] && command -v sudo &>/dev/null; then
    SUDO="sudo"
  fi

  if command -v pacman &>/dev/null; then
    local PKGS=(
      base-devel gcc make cmake aria2 wget texinfo python python-pip
      bison flex gawk bc libmpc mpfr gmp isl xz zstd lzip rsync git
      patch help2man autoconf automake libtool diffutils file ccache
      cpio pigz xorriso mtools grub ncurses util-linux libelf openssl parallel rdfind
    )
    log "Detected pacman — updating database..."
    ${SUDO} pacman -Sy --noconfirm
    log "Installing packages: ${PKGS[*]}"
    ${SUDO} pacman -S --noconfirm --needed "${PKGS[@]}"
    log "pacman install complete ✓"

  elif command -v apt-get &>/dev/null; then
    local PKGS=(
      build-essential gcc g++ make cmake aria2 wget texinfo
      python3 python3-pip bison flex gawk bc
      libmpc-dev libmpfr-dev libgmp-dev libisl-dev
      xz-utils zstd lzip rsync git ccache
      patch help2man autoconf automake libtool diffutils file
      cpio pigz xorriso mtools grub-pc-bin grub-efi-amd64-bin grub-efi-ia32-bin grub-common
      ncurses-bin util-linux libelf-dev libssl-dev parallel rdfind
    )
    log "Detected apt-get — updating package lists..."
    ${SUDO} apt-get update -y
    log "Installing packages: ${PKGS[*]}"
    DEBIAN_FRONTEND=noninteractive ${SUDO} apt-get install -y --no-install-recommends "${PKGS[@]}"
    log "apt-get install complete ✓"

  elif command -v dnf &>/dev/null; then
    local PKGS=(
      gcc gcc-c++ make cmake aria2 wget texinfo
      python3 python3-pip bison flex gawk bc
      libmpc-devel mpfr-devel gmp-devel isl-devel
      xz zstd lzip rsync git ccache
      patch help2man autoconf automake libtool diffutils file
      cpio pigz xorriso mtools grub2-tools-minimal grub2-pc-modules grub2-efi-x64-modules
      ncurses util-linux elfutils-libelf-devel openssl-devel parallel rdfind
    )
    log "Detected dnf — installing packages: ${PKGS[*]}"
    ${SUDO} dnf install -y "${PKGS[@]}"
    log "dnf install complete ✓"

  else
    warn "No supported package manager found (pacman / apt-get / dnf)."
  fi

  setup_host_compilers
  mark_done "install-deps"
}

# =============================================================================
#  STEP 3 — Download Sources with aria2c (parallel + valid TAB fallback URIs)
# =============================================================================
step_download() {
  step "STEP 3 — Downloading sources to ${DOWNLOAD_DIR}"
  is_done "download" && { info "Already done — skipping."; return 0; }

  need_cmd aria2c
  mkdir -p "${DOWNLOAD_DIR}"

  local INPUT_FILE="${DOWNLOAD_DIR}/aria2_input.txt"
  : > "${INPUT_FILE}"

  for TARBALL in "${!URLS[@]}"; do
    local URL="${URLS[$TARBALL]}"
    local DEST="${DOWNLOAD_DIR}/${TARBALL}"

    if [[ -f "${DEST}" ]]; then
      log "Already exists, skipping: ${TARBALL}"
      continue
    fi

    # aria2c requires fallback URIs for the same file to be TAB-separated on ONE line
    local LINE="${URL}"
    if [[ "${URL}" == "${GNU_MIRROR}/"* ]]; then
      local GNU_PATH="${URL#${GNU_MIRROR}/}"
      for MIRROR in "${GNU_FALLBACK_MIRRORS[@]}"; do
        [[ "${MIRROR}" == "${GNU_MIRROR}" ]] && continue
        LINE+=$'\t'"${MIRROR}/${GNU_PATH}"
      done
    fi

    printf '%s\n  out=%s\n  dir=%s\n\n' "${LINE}" "${TARBALL}" "${DOWNLOAD_DIR}" >> "${INPUT_FILE}"
  done

  if [[ ! -s "${INPUT_FILE}" ]]; then
    log "All tarballs already downloaded ✓"
    mark_done "download"
    return 0
  fi

  log "Starting aria2c parallel download (8 concurrent, 4 splits)..."
  aria2c \
    --input-file="${INPUT_FILE}" \
    --max-concurrent-downloads=8 \
    --split=4 \
    --min-split-size=4M \
    --max-connection-per-server=4 \
    --continue=true \
    --retry-wait=3 \
    --max-tries=5 \
    --connect-timeout=15 \
    --timeout=45 \
    --summary-interval=30 \
    --console-log-level=notice \
    --file-allocation=none

  log "All downloads complete ✓"
  mark_done "download"
}

# =============================================================================
#  STEP 4 — Extract Sources (Parallel)
# =============================================================================
extract_one() {
  local TARBALL="$1"
  local ARCHIVE="${DOWNLOAD_DIR}/${TARBALL}"
  local DIRNAME="${TARBALL%.tar.*}"
  local DEST="${SOURCES_DIR}/${DIRNAME}"

  [[ -f "${ARCHIVE}" ]] || die "Archive not found: ${ARCHIVE} — run download step first."
  if [[ -d "${DEST}" ]]; then
    log "Already extracted: ${DIRNAME}"
    return 0
  fi

  log "Extracting ${TARBALL}..."
  case "${TARBALL}" in
    *.tar.xz)
      if xz -T0 --version &>/dev/null; then
        tar --use-compress-program="xz -T0 -d" -xf "${ARCHIVE}" -C "${SOURCES_DIR}"
      else
        tar -xJf "${ARCHIVE}" -C "${SOURCES_DIR}"
      fi
      ;;
    *.tar.gz)
      if command -v pigz &>/dev/null; then
        tar --use-compress-program="pigz -d" -xf "${ARCHIVE}" -C "${SOURCES_DIR}"
      else
        tar -xzf "${ARCHIVE}" -C "${SOURCES_DIR}"
      fi
      ;;
    *.tar.bz2) tar -xjf "${ARCHIVE}" -C "${SOURCES_DIR}" ;;
    *.tar.lz)  tar --lzip -xf "${ARCHIVE}" -C "${SOURCES_DIR}" ;;
    *.tar.zst) tar --zstd -xf "${ARCHIVE}" -C "${SOURCES_DIR}" ;;
    *) die "Unknown archive format: ${TARBALL}" ;;
  esac
}

step_extract() {
  step "STEP 4 — Extracting sources in parallel to ${SOURCES_DIR}"
  is_done "extract" && { info "Already done — skipping."; return 0; }

  mkdir -p "${SOURCES_DIR}"
  local max_workers=$(( JOBS < 6 ? JOBS : 6 ))
  local pids=()
  local running=0

  for TARBALL in "${!URLS[@]}"; do
    extract_one "${TARBALL}" &
    pids+=("$!")
    running=$(( running + 1 ))
    if (( running >= max_workers )); then
      wait -n
      running=$(( running - 1 ))
    fi
  done

  local failed=0
  for pid in "${pids[@]}"; do
    wait "${pid}" || failed=1
  done
  (( failed == 0 )) || die "One or more archive extractions failed."

  log "All sources extracted ✓"
  mark_done "extract"
}

# =============================================================================
#  STEP 5 — Prepare directories & environment
# =============================================================================
step_prepare_env() {
  step "STEP 5 — Preparing build environment"
  export PATH="${TOOLCHAIN_DIR}/bin:${PATH}"
  is_done "prepare-env" && { info "Already done — skipping."; return 0; }

  mkdir -p "${BUILD_DIR}"/{binutils-stage1,gcc-stage1,glibc-headers,glibc,gcc-stage2,libgcc}
  mkdir -p "${TOOLCHAIN_DIR}/bin" "${ARTIFACTS_DIR}" "${SYSROOT}" "${BUILD_DIR}"

  log "Environment prepared ✓"
  info "PATH prefix: ${TOOLCHAIN_DIR}/bin"
  mark_done "prepare-env"
}

# =============================================================================
#  STEP 5b — Fetch & Extract Rootfs Template
# =============================================================================
step_rootfs_template() {
  step "STEP 5b — Fetching rootfs template"
  is_done "rootfs-template" && { info "Already done — skipping."; return 0; }

  local TARBALL="${DOWNLOAD_DIR}/mcrootfs.tar.xz"
  mkdir -p "${DOWNLOAD_DIR}"

  if [[ ! -f "${TARBALL}" ]]; then
    log "Downloading rootfs template..."
    if command -v aria2c &>/dev/null; then
      aria2c -x 4 -s 4 -d "${DOWNLOAD_DIR}" -o "mcrootfs.tar.xz" "${ROOTFS_TEMPLATE_URL}"
    else
      wget -c --show-progress -O "${TARBALL}" "${ROOTFS_TEMPLATE_URL}"
    fi
  else
    log "Rootfs template already downloaded, skipping."
  fi

  log "Extracting rootfs template to ${SYSROOT}..."
  rm -rf "${SYSROOT}"
  mkdir -p "${SYSROOT}" "${SYSROOT}/dev" "${SYSROOT}/proc" "${SYSROOT}/sys" "${SYSROOT}/run"
  (cd "${SYSROOT}" && ln -sfn System/Library/VirtualFS/TempFS tmp)
  tar -xJf "${TARBALL}" -C "${SYSROOT}"

  log "Rootfs template extracted ✓"
  mark_done "rootfs-template"
}

# =============================================================================
#  STEP 6 — Install Linux Kernel Headers
# =============================================================================
step_linux_headers() {
  step "STEP 6 — Installing Linux ${VER_LINUX} kernel headers"
  is_done "linux-headers" && { info "Already done — skipping."; return 0; }

  local SRC="${SOURCES_DIR}/linux-${VER_LINUX}"
  [[ -d "${SRC}" ]] || die "Linux source not found: ${SRC}"

  cd "${SRC}"
  log "Installing kernel headers to ${SYSROOT}/usr..."
  make -j"${JOBS}" mrproper
  make -j"${JOBS}" headers_install \
    ARCH="${KERNEL_HDR_ARCH}" \
    INSTALL_HDR_PATH="${SYSROOT}/usr"

  find "${SYSROOT}/usr/include" \( -name '.*' -o -name 'Makefile' \) -delete 2>/dev/null || true

  log "Kernel headers installed ✓"
  mark_done "linux-headers"
}

# =============================================================================
#  STEP 7 — Build Binutils (Stage 1 — Cross)
# =============================================================================
step_binutils_stage1() {
  step "STEP 7 — Building Binutils ${VER_BINUTILS} (Stage 1 cross)"
  is_done "binutils-stage1" && { info "Already done — skipping."; return 0; }

  local SRC="${SOURCES_DIR}/binutils-${VER_BINUTILS}"
  local BLD="${BUILD_DIR}/binutils-stage1"
  [[ -d "${SRC}" ]] || die "Binutils source not found: ${SRC}"

  mkdir -p "${BLD}"
  cd "${BLD}"

  log "Configuring Binutils..."
  CC="${HOST_CC}" \
  CXX="${HOST_CXX}" \
  CFLAGS="${HOST_CFLAGS}" \
  CXXFLAGS="${HOST_CXXFLAGS}" \
  "${SRC}/configure" \
    --prefix="${TOOLCHAIN_DIR}" \
    --target="${TARGET}" \
    --with-sysroot="${SYSROOT}" \
    --with-lib-path="${TOOLCHAIN_DIR}/lib" \
    --disable-nls \
    --disable-werror \
    --disable-gdb \
    --disable-gdbserver \
    --disable-sim \
    --enable-64-bit-bfd \
    --enable-gprofng=no \
    >"${BLD}/configure.log" 2>&1

  log "Building Binutils (${JOBS} jobs)..."
  make -j"${JOBS}" >"${BLD}/build.log" 2>&1

  log "Installing Binutils..."
  make -j"${JOBS}" install >"${BLD}/install.log" 2>&1

  log "Binutils Stage 1 complete ✓"
  mark_done "binutils-stage1"
}

# =============================================================================
#  STEP 8 — Build GCC (Stage 1 — C only, no libc)
# =============================================================================
step_gcc_stage1() {
  step "STEP 8 — Building GCC ${VER_GCC} (Stage 1 — C only)"
  is_done "gcc-stage1" && { info "Already done — skipping."; return 0; }

  local SRC="${SOURCES_DIR}/gcc-${VER_GCC}"
  local BLD="${BUILD_DIR}/gcc-stage1"
  [[ -d "${SRC}" ]] || die "GCC source not found: ${SRC}"

  if [[ "${FORCE_GCC_PREREQS}" == "0" ]] && has_host_gcc_math_libs; then
    info "Using host system GMP/MPFR/MPC libraries (skips download_prerequisites & duplicate builds)."
  elif [[ ! -d "${SRC}/gmp" ]]; then
    log "Host math headers missing — downloading GCC prerequisites (gmp, mpfr, mpc)..."
    (cd "${SRC}" && ./contrib/download_prerequisites)
  fi

  mkdir -p "${BLD}"
  cd "${BLD}"

  log "Configuring GCC Stage 1..."
  CC="${HOST_CC}" \
  CXX="${HOST_CXX}" \
  CFLAGS="${HOST_CFLAGS}" \
  CXXFLAGS="${HOST_CXXFLAGS}" \
  CFLAGS_FOR_TARGET="${TARGET_CFLAGS}" \
  CXXFLAGS_FOR_TARGET="${TARGET_CXXFLAGS}" \
  "${SRC}/configure" \
    --prefix="${TOOLCHAIN_DIR}" \
    --build="$(uname -m)-linux-gnu" \
    --host="$(uname -m)-linux-gnu" \
    --target="${TARGET}" \
    ${GCC_ARCH_FLAGS[@]+"${GCC_ARCH_FLAGS[@]}"} \
    --with-sysroot="${SYSROOT}" \
    --with-newlib \
    --without-headers \
    --enable-languages=c \
    --enable-checking=release \
    --disable-shared \
    --disable-threads \
    --disable-libatomic \
    --disable-libgomp \
    --disable-libitm \
    --disable-libsanitizer \
    --disable-libquadmath \
    --disable-libssp \
    --disable-libvtv \
    --disable-libstdcxx \
    --disable-decimal-float \
    --disable-nls \
    --disable-multilib \
    --disable-bootstrap \
    >"${BLD}/configure.log" 2>&1

  log "Building GCC Stage 1 compiler only (${JOBS} jobs)..."
  make -j"${JOBS}" all-gcc >"${BLD}/build.log" 2>&1

  log "Installing GCC Stage 1 compiler only..."
  make install-gcc >"${BLD}/install.log" 2>&1

  log "GCC Stage 1 complete ✓"
  mark_done "gcc-stage1"
}

# =============================================================================
#  STEP 9 — Install glibc Headers & Startup Files
# =============================================================================
step_glibc_headers() {
  step "STEP 9 — Installing glibc ${VER_GLIBC} headers & startup files"
  is_done "glibc-headers" && { info "Already done — skipping."; return 0; }

  local SRC="${SOURCES_DIR}/glibc-${VER_GLIBC}"
  local BLD="${BUILD_DIR}/glibc-headers"
  [[ -d "${SRC}" ]] || die "glibc source not found: ${SRC}"

  mkdir -p "${BLD}"
  cd "${BLD}"

  log "Configuring glibc (headers only)..."
  CFLAGS="${TARGET_CFLAGS}" \
  "${SRC}/configure" \
    --prefix=/usr \
    --host="${TARGET}" \
    --build="$(uname -m)-linux-gnu" \
    --with-headers="${SYSROOT}/usr/include" \
    --enable-kernel=5.4 \
    --disable-nls \
    --disable-sanity-checks \
    libc_cv_slibdir=/lib \
    libc_cv_forced_unwind=yes \
    >"${BLD}/configure.log" 2>&1

  mkdir -p "${SYSROOT}/usr/include" "${SYSROOT}/usr/lib" "${SYSROOT}/lib" "${SYSROOT}/lib64"

  log "Installing glibc headers..."
  make -j"${JOBS}" install-bootstrap-headers=yes install-headers \
    DESTDIR="${SYSROOT}" \
    >"${BLD}/install-headers.log" 2>&1

  log "Building glibc startup files..."
  make -j"${JOBS}" csu/subdir_lib >"${BLD}/csu.log" 2>&1

  install -v csu/crt1.o csu/crti.o csu/crtn.o "${SYSROOT}/usr/lib/"

  "${TARGET}-gcc" \
    -nostdlib \
    -nostartfiles \
    -shared \
    -x c /dev/null \
    -o "${SYSROOT}/usr/lib/libc.so" \
    || warn "dummy libc.so creation failed — continuing anyway"

  mkdir -p "${SYSROOT}/usr/include/gnu"
  touch "${SYSROOT}/usr/include/gnu/stubs.h"

  log "glibc headers & startup files installed ✓"
  mark_done "glibc-headers"
}

# =============================================================================
#  STEP 9b — Build target libgcc after glibc headers/startfiles
# =============================================================================
step_libgcc() {
  step "STEP 9b — Building target libgcc with glibc headers/startfiles"
  is_done "libgcc" && { info "Already done — skipping."; return 0; }

  local BLD="${BUILD_DIR}/gcc-stage1"
  [[ -d "${BLD}" ]] || die "GCC Stage 1 build directory not found: ${BLD}"

  mkdir -p "${BUILD_DIR}/libgcc"
  cd "${BLD}"

  log "Building target libgcc (${JOBS} jobs)..."
  make -j"${JOBS}" all-target-libgcc >"${BUILD_DIR}/libgcc/build.log" 2>&1

  log "Installing target libgcc..."
  make install-target-libgcc >"${BUILD_DIR}/libgcc/install.log" 2>&1

  log "target libgcc complete ✓"
  mark_done "libgcc"
}

# =============================================================================
#  STEP 10 — Build Full glibc
# =============================================================================
step_glibc_full() {
  step "STEP 10 — Building full glibc ${VER_GLIBC}"
  is_done "glibc-full" && { info "Already done — skipping."; return 0; }

  local SRC="${SOURCES_DIR}/glibc-${VER_GLIBC}"
  local BLD="${BUILD_DIR}/glibc"
  [[ -d "${SRC}" ]] || die "glibc source not found: ${SRC}"

  mkdir -p "${BLD}"
  cd "${BLD}"

  local GLIBC_CXX="false"
  command -v "${TARGET}-g++" &>/dev/null && GLIBC_CXX="${TARGET}-g++"

  log "Configuring glibc (full build)..."
  CC="${TARGET}-gcc" \
  CXX="${GLIBC_CXX}" \
  AR="${TARGET}-ar" \
  RANLIB="${TARGET}-ranlib" \
  CFLAGS="${TARGET_CFLAGS}" \
  CXXFLAGS="${TARGET_CXXFLAGS}" \
  "${SRC}/configure" \
    --prefix=/usr \
    --host="${TARGET}" \
    --build="$(uname -m)-linux-gnu" \
    --with-headers="${SYSROOT}/usr/include" \
    --enable-kernel=5.4 \
    --enable-shared \
    --enable-stack-protector=strong \
    --disable-nls \
    --disable-werror \
    --disable-profile \
    libc_cv_slibdir=/lib \
    libc_cv_forced_unwind=yes \
    libc_cv_cxx_link_ok=no \
    >"${BLD}/configure.log" 2>&1

  log "Building glibc (${JOBS} jobs)..."
  make -j"${JOBS}" >"${BLD}/build.log" 2>&1

  log "Installing glibc to sysroot..."
  make -j"${JOBS}" install DESTDIR="${SYSROOT}" >"${BLD}/install.log" 2>&1

  log "glibc full build complete ✓"
  mark_done "glibc-full"
}

# =============================================================================
#  STEP 11 — Build GCC (Stage 2 — Full C/C++)
# =============================================================================
step_gcc_stage2() {
  step "STEP 11 — Building GCC ${VER_GCC} (Stage 2 — full C/C++)"
  is_done "gcc-stage2" && { info "Already done — skipping."; return 0; }

  local SRC="${SOURCES_DIR}/gcc-${VER_GCC}"
  local BLD="${BUILD_DIR}/gcc-stage2"
  [[ -d "${SRC}" ]] || die "GCC source not found: ${SRC}"

  if [[ "${CLEAN_STAGE2}" == "1" ]]; then
    log "CLEAN_STAGE2=1 — removing previous build directory..."
    rm -rf "${BLD}"
  fi
  mkdir -p "${BLD}"
  cd "${BLD}"

  local LTO_FLAG="--disable-lto"
  [[ "${ENABLE_LTO}" == "1" ]] && LTO_FLAG="--enable-lto"

  if [[ ! -f "${BLD}/Makefile" ]]; then
    log "Configuring GCC Stage 2 (${LTO_FLAG})..."
    CC="${HOST_CC}" \
    CXX="${HOST_CXX}" \
    CFLAGS="${HOST_CFLAGS}" \
    CXXFLAGS="${HOST_CXXFLAGS}" \
    CFLAGS_FOR_TARGET="${TARGET_CFLAGS}" \
    CXXFLAGS_FOR_TARGET="${TARGET_CXXFLAGS}" \
    "${SRC}/configure" \
      --prefix="${TOOLCHAIN_DIR}" \
      --build="$(uname -m)-linux-gnu" \
      --host="$(uname -m)-linux-gnu" \
      --target="${TARGET}" \
      ${GCC_ARCH_FLAGS[@]+"${GCC_ARCH_FLAGS[@]}"} \
      --with-sysroot="${SYSROOT}" \
      --enable-languages=c,c++ \
      --enable-checking=release \
      --enable-shared \
      --enable-threads=posix \
      --enable-__cxa_atexit \
      --enable-clocale=gnu \
      --disable-libstdcxx-backtrace \
      --disable-libstdcxx-pch \
      --with-native-system-header-dir=/usr/include \
      "${LTO_FLAG}" \
      --enable-default-pie \
      --enable-default-ssp \
      --disable-nls \
      --disable-multilib \
      --disable-bootstrap \
      --disable-libgomp \
      --disable-libitm \
      --disable-libsanitizer \
      --disable-libquadmath \
      --disable-libvtv \
      --disable-libssp \
      >"${BLD}/configure.log" 2>&1
  else
    info "Reusing existing GCC Stage 2 Makefile (set CLEAN_STAGE2=1 to force clean)."
  fi

  log "Building GCC Stage 2 core targets (${JOBS} jobs)..."
  make -j"${JOBS}" all-gcc all-target-libgcc all-target-libatomic all-target-libstdc++-v3 >"${BLD}/build.log" 2>&1

  log "Installing GCC Stage 2..."
  make install-gcc install-target-libgcc install-target-libatomic install-target-libstdc++-v3 >"${BLD}/install.log" 2>&1

  ln -sfv "${TARGET}-gcc" "${TOOLCHAIN_DIR}/bin/${TARGET}-cc" 2>/dev/null || true

  log "Verifying ${TARGET}-gcc can compile and link a target executable..."
  printf 'int main(void){return 0;}\n' | "${TARGET}-gcc" -x c - -o "${BLD}/smoke-test"
  rm -f "${BLD}/smoke-test"

  log "GCC Stage 2 complete ✓"
  mark_done "gcc-stage2"
}

# ─── Helper for safe concurrent DESTDIR installs ─────────────────────────────
install_to_sysroot() {
  local bld="$1"
  local log_file="$2"
  shift 2
  if command -v flock &>/dev/null; then
    (
      flock -x 200
      make -C "${bld}" "$@" DESTDIR="${SYSROOT}" >"${log_file}" 2>&1
    ) 200>"${BUILD_DIR}/.sysroot-install.lock"
  else
    make -C "${bld}" "$@" DESTDIR="${SYSROOT}" >"${log_file}" 2>&1
  fi
}

# =============================================================================
#  STEP 12 — Build Ncurses (target)
# =============================================================================
step_ncurses() {
  step "STEP 12 — Building Ncurses ${VER_NCURSES} for target"
  is_done "ncurses" && { info "Already done — skipping."; return 0; }

  local SRC="${SOURCES_DIR}/ncurses-${VER_NCURSES}"
  local BLD="${BUILD_DIR}/ncurses"
  [[ -d "${SRC}" ]] || die "ncurses source not found: ${SRC}"

  mkdir -p "${BLD}"; cd "${BLD}"

  CC="${TARGET}-gcc" \
  CFLAGS="${TARGET_CFLAGS}" \
  "${SRC}/configure" \
    --prefix=/usr \
    --host="${TARGET}" \
    --build="$(uname -m)-linux-gnu" \
    --with-shared \
    --without-debug \
    --without-ada \
    --without-manpages \
    --without-tests \
    --enable-widec \
    --enable-pc-files \
    --with-pkg-config-libdir=/usr/lib/pkgconfig \
    >"${BLD}/configure.log" 2>&1

  make -j"${JOBS}" >"${BLD}/build.log" 2>&1
  install_to_sysroot "${BLD}" "${BLD}/install.log" install

  for lib in ncurses form panel menu; do
    ln -sfv "lib${lib}w.so" "${SYSROOT}/usr/lib/lib${lib}.so" 2>/dev/null || true
  done

  log "Ncurses complete ✓"
  mark_done "ncurses"
}

# =============================================================================
#  STEP 13 — Build Readline (target)
# =============================================================================
step_readline() {
  step "STEP 13 — Building Readline ${VER_READLINE} for target"
  is_done "readline" && { info "Already done — skipping."; return 0; }

  local SRC="${SOURCES_DIR}/readline-${VER_READLINE}"
  local BLD="${BUILD_DIR}/readline"
  [[ -d "${SRC}" ]] || die "readline source not found: ${SRC}"

  mkdir -p "${BLD}"; cd "${BLD}"

  CC="${TARGET}-gcc" \
  CFLAGS="${TARGET_CFLAGS}" \
  "${SRC}/configure" \
    --prefix=/usr \
    --host="${TARGET}" \
    --build="$(uname -m)-linux-gnu" \
    --enable-shared \
    --disable-static \
    >"${BLD}/configure.log" 2>&1

  make -j"${JOBS}" SHLIB_LIBS="-lncursesw" >"${BLD}/build.log" 2>&1
  install_to_sysroot "${BLD}" "${BLD}/install.log" install

  log "Readline complete ✓"
  mark_done "readline"
}

# =============================================================================
#  STEP 14 — Build Bash (target)
# =============================================================================
step_bash() {
  step "STEP 14 — Building Bash ${VER_BASH} for target"
  is_done "bash" && { info "Already done — skipping."; return 0; }

  local SRC="${SOURCES_DIR}/bash-${VER_BASH}"
  local BLD="${BUILD_DIR}/bash"
  [[ -d "${SRC}" ]] || die "bash source not found: ${SRC}"

  mkdir -p "${BLD}"; cd "${BLD}"

  CC="${TARGET}-gcc" \
  CFLAGS="${TARGET_CFLAGS}" \
  "${SRC}/configure" \
    --prefix=/usr \
    --host="${TARGET}" \
    --build="$(uname -m)-linux-gnu" \
    --without-bash-malloc \
    --with-installed-readline="${SYSROOT}/usr" \
    bash_cv_strtold_broken=no \
    >"${BLD}/configure.log" 2>&1

  make -j"${JOBS}" >"${BLD}/build.log" 2>&1
  install_to_sysroot "${BLD}" "${BLD}/install.log" install

  ln -sfv bash "${SYSROOT}/usr/bin/sh" 2>/dev/null || true

  log "Bash complete ✓"
  mark_done "bash"
}

# =============================================================================
#  STEPS 15–22 — Independent Userland Packages (built in parallel)
# =============================================================================
step_coreutils() {
  local pkg_jobs="${1:-${JOBS}}"
  is_done "coreutils" && { info "coreutils already done — skipping."; return 0; }

  local SRC="${SOURCES_DIR}/coreutils-${VER_COREUTILS}"
  local BLD="${BUILD_DIR}/coreutils"
  [[ -d "${SRC}" ]] || die "coreutils source not found: ${SRC}"

  mkdir -p "${BLD}"; cd "${BLD}"
  log "[coreutils] Configuring & building (${pkg_jobs} jobs)..."

  FORCE_UNSAFE_CONFIGURE=1 \
  CC="${TARGET}-gcc" \
  CFLAGS="${TARGET_CFLAGS}" \
  "${SRC}/configure" \
    --prefix=/usr \
    --host="${TARGET}" \
    --build="$(uname -m)-linux-gnu" \
    --disable-nls \
    --enable-install-program=hostname \
    --enable-no-install-program=kill,uptime \
    gl_cv_macro_MB_CUR_MAX_good=y \
    fu_cv_sys_mounted_mtab=yes \
    >"${BLD}/configure.log" 2>&1

  make -j"${pkg_jobs}" >"${BLD}/build.log" 2>&1
  install_to_sysroot "${BLD}" "${BLD}/install.log" install

  log "Coreutils complete ✓"
  mark_done "coreutils"
}

step_inetutils() {
  local pkg_jobs="${1:-${JOBS}}"
  is_done "inetutils" && { info "inetutils already done — skipping."; return 0; }

  local SRC="${SOURCES_DIR}/inetutils-${VER_INETUTILS}"
  local BLD="${BUILD_DIR}/inetutils"
  [[ -d "${SRC}" ]] || die "inetutils source not found: ${SRC}"

  mkdir -p "${BLD}"; cd "${BLD}"
  log "[inetutils] Configuring & building (${pkg_jobs} jobs)..."

  CC="${TARGET}-gcc" \
  CFLAGS="${TARGET_CFLAGS}" \
  "${SRC}/configure" \
    --prefix=/usr \
    --host="${TARGET}" \
    --build="$(uname -m)-linux-gnu" \
    --disable-nls \
    --disable-servers \
    --disable-dnsdomainname \
    --disable-hostname \
    --disable-ping \
    --disable-ping6 \
    --disable-rcp \
    --disable-rexec \
    --disable-rlogin \
    --disable-rsh \
    --disable-logger \
    --disable-whois \
    --disable-ifconfig \
    --disable-traceroute \
    >"${BLD}/configure.log" 2>&1

  make -j"${pkg_jobs}" >"${BLD}/build.log" 2>&1
  install_to_sysroot "${BLD}" "${BLD}/install.log" install

  log "Inetutils complete ✓"
  mark_done "inetutils"
}

step_sed() {
  local pkg_jobs="${1:-${JOBS}}"
  is_done "sed" && { info "sed already done — skipping."; return 0; }

  local SRC="${SOURCES_DIR}/sed-${VER_SED}"
  local BLD="${BUILD_DIR}/sed"
  [[ -d "${SRC}" ]] || die "sed source not found: ${SRC}"

  mkdir -p "${BLD}"; cd "${BLD}"
  log "[sed] Configuring & building (${pkg_jobs} jobs)..."

  CC="${TARGET}-gcc" \
  CFLAGS="${TARGET_CFLAGS}" \
  "${SRC}/configure" \
    --prefix=/usr \
    --host="${TARGET}" \
    --build="$(uname -m)-linux-gnu" \
    --disable-nls \
    >"${BLD}/configure.log" 2>&1

  make -j"${pkg_jobs}" >"${BLD}/build.log" 2>&1
  install_to_sysroot "${BLD}" "${BLD}/install.log" install

  log "sed complete ✓"
  mark_done "sed"
}

step_gawk() {
  local pkg_jobs="${1:-${JOBS}}"
  is_done "gawk" && { info "gawk already done — skipping."; return 0; }

  local SRC="${SOURCES_DIR}/gawk-${VER_GAWK}"
  local BLD="${BUILD_DIR}/gawk"
  [[ -d "${SRC}" ]] || die "gawk source not found: ${SRC}"

  mkdir -p "${BLD}"; cd "${BLD}"
  log "[gawk] Configuring & building (${pkg_jobs} jobs)..."

  CC="${TARGET}-gcc" \
  CFLAGS="${TARGET_CFLAGS}" \
  "${SRC}/configure" \
    --prefix=/usr \
    --host="${TARGET}" \
    --build="$(uname -m)-linux-gnu" \
    --disable-nls \
    --without-mpfr \
    >"${BLD}/configure.log" 2>&1

  make -j"${pkg_jobs}" >"${BLD}/build.log" 2>&1
  install_to_sysroot "${BLD}" "${BLD}/install.log" install

  log "gawk complete ✓"
  mark_done "gawk"
}

step_m4() {
  local pkg_jobs="${1:-${JOBS}}"
  is_done "m4" && { info "m4 already done — skipping."; return 0; }

  local SRC="${SOURCES_DIR}/m4-${VER_M4}"
  local BLD="${BUILD_DIR}/m4"
  [[ -d "${SRC}" ]] || die "m4 source not found: ${SRC}"

  mkdir -p "${BLD}"; cd "${BLD}"
  log "[m4] Configuring & building (${pkg_jobs} jobs)..."

  CC="${TARGET}-gcc" \
  CFLAGS="${TARGET_CFLAGS}" \
  "${SRC}/configure" \
    --prefix=/usr \
    --host="${TARGET}" \
    --build="$(uname -m)-linux-gnu" \
    --disable-nls \
    >"${BLD}/configure.log" 2>&1

  make -j"${pkg_jobs}" >"${BLD}/build.log" 2>&1
  install_to_sysroot "${BLD}" "${BLD}/install.log" install

  log "m4 complete ✓"
  mark_done "m4"
}

step_diffutils() {
  local pkg_jobs="${1:-${JOBS}}"
  is_done "diffutils" && { info "diffutils already done — skipping."; return 0; }

  local SRC="${SOURCES_DIR}/diffutils-${VER_DIFFUTILS}"
  local BLD="${BUILD_DIR}/diffutils"
  [[ -d "${SRC}" ]] || die "diffutils source not found: ${SRC}"

  mkdir -p "${BLD}"; cd "${BLD}"
  log "[diffutils] Configuring & building (${pkg_jobs} jobs)..."

  CC="${TARGET}-gcc" \
  CFLAGS="${TARGET_CFLAGS}" \
  "${SRC}/configure" \
    --prefix=/usr \
    --host="${TARGET}" \
    --build="$(uname -m)-linux-gnu" \
    --disable-nls \
    >"${BLD}/configure.log" 2>&1

  make -j"${pkg_jobs}" >"${BLD}/build.log" 2>&1
  install_to_sysroot "${BLD}" "${BLD}/install.log" install

  log "diffutils complete ✓"
  mark_done "diffutils"
}

step_findutils() {
  local pkg_jobs="${1:-${JOBS}}"
  is_done "findutils" && { info "findutils already done — skipping."; return 0; }

  local SRC="${SOURCES_DIR}/findutils-${VER_FINDUTILS}"
  local BLD="${BUILD_DIR}/findutils"
  [[ -d "${SRC}" ]] || die "findutils source not found: ${SRC}"

  mkdir -p "${BLD}"; cd "${BLD}"
  log "[findutils] Configuring & building (${pkg_jobs} jobs)..."

  CC="${TARGET}-gcc" \
  CFLAGS="${TARGET_CFLAGS}" \
  "${SRC}/configure" \
    --prefix=/usr \
    --host="${TARGET}" \
    --build="$(uname -m)-linux-gnu" \
    --disable-nls \
    >"${BLD}/configure.log" 2>&1

  make -j"${pkg_jobs}" >"${BLD}/build.log" 2>&1
  install_to_sysroot "${BLD}" "${BLD}/install.log" install

  log "findutils complete ✓"
  mark_done "findutils"
}

step_grep() {
  local pkg_jobs="${1:-${JOBS}}"
  is_done "grep" && { info "grep already done — skipping."; return 0; }

  local SRC="${SOURCES_DIR}/grep-${VER_GREP}"
  local BLD="${BUILD_DIR}/grep"
  [[ -d "${SRC}" ]] || die "grep source not found: ${SRC}"

  mkdir -p "${BLD}"; cd "${BLD}"
  log "[grep] Configuring & building (${pkg_jobs} jobs)..."

  CC="${TARGET}-gcc" \
  CFLAGS="${TARGET_CFLAGS}" \
  "${SRC}/configure" \
    --prefix=/usr \
    --host="${TARGET}" \
    --build="$(uname -m)-linux-gnu" \
    --disable-nls \
    >"${BLD}/configure.log" 2>&1

  make -j"${pkg_jobs}" >"${BLD}/build.log" 2>&1
  install_to_sysroot "${BLD}" "${BLD}/install.log" install

  log "grep complete ✓"
  mark_done "grep"
}

step_userland_parallel() {
  step "STEPS 15–22 — Building independent target utilities in parallel"
  local pkgs=(step_coreutils step_inetutils step_sed step_gawk step_m4 step_findutils step_grep)
  local workers="${USERLAND_PARALLEL}"
  (( workers > JOBS )) && workers="${JOBS}"
  (( workers < 1 )) && workers=1
  local pkg_jobs=$(( (JOBS + workers - 1) / workers ))
  (( pkg_jobs < 1 )) && pkg_jobs=1

  info "Running ${#pkgs[@]} packages with up to ${workers} concurrent workers (${pkg_jobs} make jobs each)..."

  local pids=()
  local names=()
  local running=0

  for fn in "${pkgs[@]}"; do
    ( "${fn}" "${pkg_jobs}" ) &
    pids+=("$!")
    names+=("${fn}")
    running=$(( running + 1 ))
    if (( running >= workers )); then
      wait -n || true
      running=$(( running - 1 ))
    fi
  done

  local failed=0
  for i in "${!pids[@]}"; do
    if ! wait "${pids[$i]}"; then
      warn "Parallel userland build failed: ${names[$i]} (check ${BUILD_DIR}/${names[$i]#step_}/)"
      failed=1
    fi
  done
  (( failed == 0 )) || die "One or more target utility builds failed."
  log "All independent target utilities complete ✓"
}

# =============================================================================
#  STEP 22b — Build fastfetch (target)
# =============================================================================
step_fastfetch() {
  step "STEP 22b — Building fastfetch ${VER_FASTFETCH} for target"
  is_done "fastfetch" && { info "Already done — skipping."; return 0; }

  local SRC="${SOURCES_DIR}/fastfetch-${VER_FASTFETCH}"
  local BLD="${BUILD_DIR}/fastfetch"
  [[ -d "${SRC}" ]] || die "fastfetch source not found: ${SRC}"

  rm -rf "${BLD}"
  mkdir -p "${BLD}"

  log "Configuring fastfetch ${VER_FASTFETCH} via CMake (${TARGET})..."
  PKG_CONFIG_LIBDIR="${SYSROOT}/usr/lib/pkgconfig" \
  cmake -S "${SRC}" -B "${BLD}" \
    -DCMAKE_SYSTEM_NAME=Linux \
    -DCMAKE_SYSTEM_PROCESSOR="${TARGET_ARCH}" \
    -DCMAKE_C_COMPILER="${TARGET}-gcc" \
    -DCMAKE_CXX_COMPILER="${TARGET}-g++" \
    -DCMAKE_AR="${TOOLCHAIN_DIR}/bin/${TARGET}-ar" \
    -DCMAKE_RANLIB="${TOOLCHAIN_DIR}/bin/${TARGET}-ranlib" \
    -DCMAKE_SYSROOT="${SYSROOT}" \
    -DCMAKE_FIND_ROOT_PATH="${SYSROOT}" \
    -DCMAKE_FIND_ROOT_PATH_MODE_PROGRAM=NEVER \
    -DCMAKE_FIND_ROOT_PATH_MODE_LIBRARY=ONLY \
    -DCMAKE_FIND_ROOT_PATH_MODE_INCLUDE=ONLY \
    -DCMAKE_FIND_ROOT_PATH_MODE_PACKAGE=ONLY \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX=/usr \
    -DCMAKE_C_FLAGS="${TARGET_CFLAGS}" \
    -DCMAKE_CXX_FLAGS="${TARGET_CXXFLAGS}" \
    -DENABLE_LTO=OFF \
    -DENABLE_SYSTEM_YYJSON=OFF \
    -DENABLE_IMAGE_LOGO=OFF \
    -DENABLE_ZLIB=OFF \
    -DENABLE_LUA=OFF \
    -DENABLE_LIBZFS=OFF \
    -DENABLE_VULKAN=OFF \
    -DENABLE_WAYLAND=OFF \
    -DENABLE_XCB_RANDR=OFF \
    -DENABLE_XRANDR=OFF \
    -DENABLE_DRM=OFF \
    -DENABLE_VADRM=OFF \
    -DENABLE_VAX11=OFF \
    -DENABLE_VDPAU=OFF \
    -DENABLE_GIO=OFF \
    -DENABLE_DCONF=OFF \
    -DENABLE_EET=OFF \
    -DENABLE_DBUS=OFF \
    -DENABLE_SQLITE3=OFF \
    -DENABLE_RPM=OFF \
    -DENABLE_EGL=OFF \
    -DENABLE_GLX=OFF \
    -DENABLE_OPENCL=OFF \
    -DENABLE_ELF=OFF \
    -DENABLE_THREADS=ON \
    -DBUILD_FLASHFETCH=OFF \
    -DBUILD_TESTS=OFF \
    -DSET_TWEAK=OFF \
    >"${BLD}/configure.log" 2>&1

  log "Building fastfetch (${JOBS} jobs)..."
  cmake --build "${BLD}" --target fastfetch -j"${JOBS}" >"${BLD}/build.log" 2>&1

  log "Installing fastfetch to ${SYSROOT}..."
  DESTDIR="${SYSROOT}" cmake --install "${BLD}" >"${BLD}/install.log" 2>&1
  [[ -x "${SYSROOT}/usr/bin/fastfetch" ]] || die "fastfetch binary missing after install"

  log "fastfetch ${VER_FASTFETCH} complete ✓"
  mark_done "fastfetch"
}

# =============================================================================
#  STEP 22c — Install linux-firmware (latest)
# =============================================================================
step_linux_firmware() {
  if [[ "${INSTALL_FIRMWARE}" != "1" ]]; then
    info "INSTALL_FIRMWARE=0 — skipping linux-firmware installation."
    return 0
  fi

  step "STEP 22c — Installing linux-firmware ${VER_LINUX_FIRMWARE} (${FIRMWARE_COMPRESS})"
  is_done "linux-firmware" && { info "Already done — skipping."; return 0; }

  local SRC="${SOURCES_DIR}/linux-firmware-${VER_LINUX_FIRMWARE}"
  local FW_DEST="${SYSROOT}/System/Library/Kernel/Firmware"
  local BLD="${BUILD_DIR}/linux-firmware"
  [[ -d "${SRC}" ]] || die "linux-firmware source not found: ${SRC}"

  mkdir -p "${FW_DEST}" "${BLD}"
  local COMP_ARGS=()
  case "${FIRMWARE_COMPRESS}" in
    none|"") ;;
    xz)   COMP_ARGS+=(--xz) ;;
    zstd) COMP_ARGS+=(--zstd) ;;
    *)    die "Invalid FIRMWARE_COMPRESS='${FIRMWARE_COMPRESS}' (expected: none, xz, or zstd)" ;;
  esac

  log "Copying firmware blobs into ${FW_DEST} (${JOBS} jobs, compress=${FIRMWARE_COMPRESS})..."
  (
    cd "${SRC}"
    ./copy-firmware.sh -j"${JOBS}" ${COMP_ARGS[@]+"${COMP_ARGS[@]}"} "${FW_DEST}" >"${BLD}/install.log" 2>&1
    if command -v rdfind &>/dev/null; then
      log "Deduplicating firmware blobs via rdfind..."
      ./dedup-firmware.sh "${FW_DEST}" >"${BLD}/dedup.log" 2>&1
    fi
  )

  # Expose /lib/firmware -> /System/Library/Kernel/Firmware without duplicating files
  if [[ -d "${SYSROOT}/System/Library/Arch/Standard" ]]; then
    ln -sfn ../../Kernel/Firmware "${SYSROOT}/System/Library/Arch/Standard/firmware"
  else
    mkdir -p "${SYSROOT}/lib"
    ln -sfn ../System/Library/Kernel/Firmware "${SYSROOT}/lib/firmware"
  fi

  local fw_count
  fw_count="$(find "${FW_DEST}" -type f | wc -l)"
  (( fw_count > 0 )) || die "No firmware files installed under ${FW_DEST}"

  log "linux-firmware ${VER_LINUX_FIRMWARE} installed ✓ (${fw_count} files, $(du -sh "${FW_DEST}" | cut -f1))"
  mark_done "linux-firmware"
}

# =============================================================================
#  STEP 22d — Build MochiOS Native Framebuffer Desktop (mochi-desktop)
# =============================================================================
step_mochi_desktop() {
  if [[ "${BUILD_DESKTOP}" != "1" ]]; then
    info "BUILD_DESKTOP=0 — skipping mochi-desktop build."
    return 0
  fi

  step "STEP 22d — Building MochiOS Native Framebuffer Desktop (mochi-desktop)"
  is_done "mochi-desktop" && { info "Already done — skipping."; return 0; }

  local DESKTOP_SRC=""
  for cand in "${SCRIPT_DIR}/desktop" "${PWD}/desktop"; do
    if [[ -f "${cand}/mochi-desktop.c" && -f "${cand}/font8x16.h" && -f "${cand}/stb_truetype.h" ]]; then
      DESKTOP_SRC="${cand}"
      break
    fi
  done

  if [[ -z "${DESKTOP_SRC}" ]]; then
    DESKTOP_SRC="${SOURCES_DIR}/mochi-desktop"
    mkdir -p "${DESKTOP_SRC}"
    local BASE_URL="${MOCHI_DESKTOP_RAW_BASE:-https://raw.githubusercontent.com/aos2458/makedistroscript/main/desktop}"
    log "Downloading mochi-desktop sources from ${BASE_URL}..."
    wget -qO "${DESKTOP_SRC}/mochi-desktop.c" "${BASE_URL}/mochi-desktop.c"
    wget -qO "${DESKTOP_SRC}/font8x16.h" "${BASE_URL}/font8x16.h"
    wget -qO "${DESKTOP_SRC}/stb_truetype.h" "${BASE_URL}/stb_truetype.h"
  fi

  local BLD="${BUILD_DIR}/mochi-desktop"
  mkdir -p "${BLD}" "${SYSROOT}/usr/bin"

  log "Cross-compiling /usr/bin/mochi-desktop (${TARGET})..."
  "${TARGET}-gcc" -std=gnu11 ${TARGET_CFLAGS} -Wall -Wextra \
    -I"${DESKTOP_SRC}" \
    -o "${SYSROOT}/usr/bin/mochi-desktop" \
    "${DESKTOP_SRC}/mochi-desktop.c" -lm \
    >"${BLD}/build.log" 2>&1
  chmod 0755 "${SYSROOT}/usr/bin/mochi-desktop"

  # Install GLSL shader suite (/System/Library/Shaders + /usr/share/mochi-desktop/shaders)
  local SHADER_DEST="${SYSROOT}/System/Library/Shaders"
  mkdir -p "${SHADER_DEST}" "${SYSROOT}/usr/share/mochi-desktop"
  local BASE_URL="${MOCHI_DESKTOP_RAW_BASE:-https://raw.githubusercontent.com/aos2458/makedistroscript/main/desktop}"
  for sf in quad.vert.glsl wallpaper.frag.glsl kawase_blur.frag.glsl liquid_glass.frag.glsl; do
    if [[ -f "${DESKTOP_SRC}/shaders/${sf}" ]]; then
      cp -f "${DESKTOP_SRC}/shaders/${sf}" "${SHADER_DEST}/${sf}"
    else
      wget -qO "${SHADER_DEST}/${sf}" "${BASE_URL}/shaders/${sf}"
    fi
  done
  if [[ -f "${DESKTOP_SRC}/mochi-glsl-host.c" ]]; then
    cp -f "${DESKTOP_SRC}/mochi-glsl-host.c" "${SHADER_DEST}/mochi-glsl-host.c"
  else
    wget -qO "${SHADER_DEST}/mochi-glsl-host.c" "${BASE_URL}/mochi-glsl-host.c" || true
  fi
  ln -sfn /System/Library/Shaders "${SYSROOT}/usr/share/mochi-desktop/shaders"

  log "mochi-desktop + GLSL shaders complete ✓ ($(du -h "${SYSROOT}/usr/bin/mochi-desktop" | cut -f1))"
  mark_done "mochi-desktop"
}

# =============================================================================
#  STEP 22e — Install System Fonts (Inter Variable, Google Sans, Noto Sans + SF Pro alias/custom slot)
# =============================================================================
step_system_fonts() {
  if [[ "${INSTALL_FONTS}" != "1" ]]; then
    info "INSTALL_FONTS=0 — skipping system fonts."
    return 0
  fi

  step "STEP 22e — Installing System Fonts (Inter Variable, Google Sans, Noto Sans + SF Pro alias)"
  is_done "system-fonts" && { info "Already done — skipping."; return 0; }

  local CACHE_F="${DOWNLOAD_DIR}/fonts"
  local DEST_F="${SYSROOT}/System/Library/Fonts"
  mkdir -p "${CACHE_F}" "${DEST_F}/Licenses" "${DEST_F}/Custom" \
           "${SYSROOT}/usr/share/fonts/truetype" "${SYSROOT}/etc/fonts"

  local GF_BASE="https://raw.githubusercontent.com/google/fonts/main/ofl"
  local -a FONT_SPECS=(
    "Inter-Variable.ttf|${GF_BASE}/inter/Inter%5Bopsz%2Cwght%5D.ttf"
    "Inter-Variable-Italic.ttf|${GF_BASE}/inter/Inter-Italic%5Bopsz%2Cwght%5D.ttf"
    "GoogleSans-Variable.ttf|${GF_BASE}/googlesans/GoogleSans%5BGRAD%2Copsz%2Cwght%5D.ttf"
    "GoogleSans-Variable-Italic.ttf|${GF_BASE}/googlesans/GoogleSans-Italic%5BGRAD%2Copsz%2Cwght%5D.ttf"
    "NotoSans-Variable.ttf|${GF_BASE}/notosans/NotoSans%5Bwdth%2Cwght%5D.ttf"
    "NotoSans-Variable-Italic.ttf|${GF_BASE}/notosans/NotoSans-Italic%5Bwdth%2Cwght%5D.ttf"
    "Licenses/Inter-OFL.txt|${GF_BASE}/inter/OFL.txt"
    "Licenses/GoogleSans-OFL.txt|${GF_BASE}/googlesans/OFL.txt"
    "Licenses/NotoSans-OFL.txt|${GF_BASE}/notosans/OFL.txt"
  )

  mkdir -p "${CACHE_F}/Licenses"
  for spec in "${FONT_SPECS[@]}"; do
    local rel="${spec%%|*}"
    local url="${spec#*|}"
    local cached="${CACHE_F}/${rel}"
    if [[ ! -s "${cached}" ]]; then
      log "Downloading font asset: ${rel}"
      wget -q --tries=3 --timeout=30 -O "${cached}.part" "${url}" \
        && mv -f "${cached}.part" "${cached}" \
        || die "Failed to download font asset: ${url}"
    fi
    cp -f "${cached}" "${DEST_F}/${rel}"
  done

  # Optional user-supplied fonts (e.g. licensed Apple SF Pro TTF/OTF via CUSTOM_FONTS_DIR)
  if [[ -n "${CUSTOM_FONTS_DIR}" && -d "${CUSTOM_FONTS_DIR}" ]]; then
    log "Copying user-supplied custom fonts from ${CUSTOM_FONTS_DIR}..."
    find "${CUSTOM_FONTS_DIR}" -maxdepth 2 -type f \( -iname '*.ttf' -o -iname '*.otf' \) -exec cp -fv {} "${DEST_F}/Custom/" \;
  fi

  cat > "${DEST_F}/Custom/README.txt" << 'EOF'
MochiOS Custom Fonts Directory (/System/Library/Fonts/Custom)
=============================================================
Bundled open-source SIL OFL-1.1 system fonts in /System/Library/Fonts:
  - Inter Variable        (Inter-Variable.ttf, Inter-Variable-Italic.ttf)
  - Google Sans           (GoogleSans-Variable.ttf, GoogleSans-Variable-Italic.ttf)
  - Noto Sans             (NotoSans-Variable.ttf, NotoSans-Variable-Italic.ttf)

San Francisco (SF Pro):
  Apple's SF Pro font license does not permit redistributing SF-Pro font files
  in a Linux ISO. By default, MochiOS configures fontconfig aliases mapping
  "SF Pro", "SF Pro Display", "SF Pro Text", "San Francisco", and "-apple-system"
  to Inter Variable -> Google Sans -> Noto Sans.

  To use your own licensed Apple SF Pro font files, place SF-Pro.ttf (or
  SF-Pro-Display-Regular.ttf / SF-Pro-Text-Regular.ttf) in this directory,
  or set CUSTOM_FONTS_DIR=/path/to/fonts when running the build script.
  mochi-desktop automatically detects and loads SF Pro when present.
EOF

  # Symlink into standard Linux /usr/share/fonts tree
  ln -sfn /System/Library/Fonts "${SYSROOT}/usr/share/fonts/truetype/mochios"

  # Write fontconfig local.conf (default sans-serif stack + SF Pro alias)
  cat > "${SYSROOT}/etc/fonts/local.conf" << 'EOF'
<?xml version="1.0"?>
<!DOCTYPE fontconfig SYSTEM "urn:fontconfig:fonts.dtd">
<fontconfig>
  <dir>/System/Library/Fonts</dir>
  <dir>/System/Library/Fonts/Custom</dir>

  <alias>
    <family>sans-serif</family>
    <prefer>
      <family>Inter</family>
      <family>Google Sans</family>
      <family>Noto Sans</family>
    </prefer>
  </alias>

  <alias>
    <family>system-ui</family>
    <prefer>
      <family>Inter</family>
      <family>Google Sans</family>
      <family>Noto Sans</family>
    </prefer>
  </alias>

  <!-- Map San Francisco / SF Pro names: prefers user-installed SF Pro, falls back to Inter -->
  <alias><family>SF Pro</family><prefer><family>SF Pro</family><family>Inter</family><family>Google Sans</family><family>Noto Sans</family></prefer></alias>
  <alias><family>SF Pro Display</family><prefer><family>SF Pro Display</family><family>SF Pro</family><family>Inter</family></prefer></alias>
  <alias><family>SF Pro Text</family><prefer><family>SF Pro Text</family><family>SF Pro</family><family>Inter</family></prefer></alias>
  <alias><family>San Francisco</family><prefer><family>SF Pro</family><family>Inter</family><family>Noto Sans</family></prefer></alias>
  <alias><family>-apple-system</family><prefer><family>SF Pro</family><family>Inter</family><family>Google Sans</family><family>Noto Sans</family></prefer></alias>
  <alias><family>BlinkMacSystemFont</family><prefer><family>SF Pro</family><family>Inter</family><family>Google Sans</family><family>Noto Sans</family></prefer></alias>
</fontconfig>
EOF
  cp -f "${SYSROOT}/etc/fonts/local.conf" "${DEST_F}/fonts.conf"

  log "System fonts installed ✓ ($(du -sh "${DEST_F}" | cut -f1))"
  mark_done "system-fonts"
}

# =============================================================================
#  STEP 23 — Finalize sysroot layout, runtime libs, strip & PID-1 /init
# =============================================================================
step_finalize_layout() {
  step "STEP 23 — Finalizing ${DISTRO_NAME} sysroot layout & PID-1 /init"
  is_done "finalize-layout" && { info "Already done — skipping."; return 0; }

  mkdir -p "${SYSROOT}/lib64" "${SYSROOT}/usr/bin" "${SYSROOT}/usr/lib" \
           "${SYSROOT}/dev" "${SYSROOT}/proc" "${SYSROOT}/sys" "${SYSROOT}/run"

  # Ensure dynamic linker is reachable and clear stale x86_64 ld.so.cache on non-x86_64 builds
  if [[ -f "${SYSROOT}/lib/ld-linux-x86-64.so.2" && ! -e "${SYSROOT}/lib64/ld-linux-x86-64.so.2" ]]; then
    cp -a "${SYSROOT}/lib/ld-linux-x86-64.so.2" "${SYSROOT}/lib64/ld-linux-x86-64.so.2"
  fi
  if [[ "${TARGET_ARCH}" != "x86_64" ]]; then
    rm -f "${SYSROOT}/etc/ld.so.cache" "${SYSROOT}/System/Library/Configurations/ld.so.cache"
  fi

  # Install target GCC runtime shared libraries (libgcc_s, libstdc++) into sysroot
  for libdir in "${TOOLCHAIN_DIR}/${TARGET}/lib64" "${TOOLCHAIN_DIR}/${TARGET}/lib"; do
    if [[ -d "${libdir}" ]]; then
      cp -a "${libdir}"/libgcc_s.so* "${SYSROOT}/usr/lib/" 2>/dev/null || true
      cp -a "${libdir}"/libatomic.so* "${SYSROOT}/usr/lib/" 2>/dev/null || true
      cp -a "${libdir}"/libstdc++.so* "${SYSROOT}/usr/lib/" 2>/dev/null || true
    fi
  done

  if [[ -f "${SYSROOT}/usr/bin/bash" && ! -e "${SYSROOT}/bin" ]]; then
    ln -sfv usr/bin "${SYSROOT}/bin" 2>/dev/null || true
  fi
  if [[ -f "${SYSROOT}/usr/bin/bash" && ! -e "${SYSROOT}/usr/bin/sh" ]]; then
    ln -sfv bash "${SYSROOT}/usr/bin/sh" 2>/dev/null || true
  fi

  # Build minimal C PID-1 /init binary using our cross-compiler (mounts virtual FS directly via syscalls)
  log "Compiling PID-1 /init binary..."
  cat > "${BUILD_DIR}/init.c" << 'EOF'
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

static void safe_mkdir(const char *path, mode_t mode) {
    if (mkdir(path, mode) != 0 && errno != EEXIST) {
        perror(path);
    }
}

static void safe_mount(const char *src, const char *target, const char *fstype, unsigned long flags) {
    if (mount(src, target, fstype, flags, NULL) != 0 && errno != EBUSY) {
        fprintf(stderr, "init: mount %s -> %s (%s) failed: %s\n", src, target, fstype, strerror(errno));
    }
}

static void print_file(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return;
    char buf[512];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
        (void)fwrite(buf, 1, n, stdout);
    }
    fclose(f);
}

static int has_cmdline_flag(const char *flag) {
    FILE *f = fopen("/proc/cmdline", "r");
    if (!f) return 0;
    char buf[1024];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    return strstr(buf, flag) != NULL;
}

int main(void) {
    safe_mkdir("/dev", 0755);
    safe_mkdir("/proc", 0555);
    safe_mkdir("/sys", 0555);
    safe_mkdir("/run", 0755);
    safe_mkdir("/tmp", 01777);

    safe_mount("devtmpfs", "/dev", "devtmpfs", 0);
    safe_mount("proc", "/proc", "proc", 0);
    safe_mount("sysfs", "/sys", "sysfs", 0);
    safe_mount("tmpfs", "/run", "tmpfs", 0);
    safe_mount("tmpfs", "/tmp", "tmpfs", 0);
    safe_mkdir("/dev/pts", 0755);
    safe_mount("devpts", "/dev/pts", "devpts", 0);

    int fd = open("/dev/console", O_RDWR);
    if (fd >= 0) {
        dup2(fd, STDIN_FILENO);
        dup2(fd, STDOUT_FILENO);
        dup2(fd, STDERR_FILENO);
        if (fd > 2) close(fd);
    }

    setenv("PATH", "/usr/bin:/usr/sbin:/bin:/sbin", 1);
    setenv("HOME", "/root", 1);
    setenv("TERM", "linux", 1);
    setenv("PS1", "[\\u@mochilinux \\W]# ", 1);

    printf("\n=== MochiLinux Live Environment Ready ===\n");
    print_file("/etc/os-release");
    printf("\n");
    fflush(stdout);

    if (access("/usr/bin/fastfetch", X_OK) == 0) {
        pid_t ff = fork();
        if (ff == 0) {
            char *ff_argv[] = { "/usr/bin/fastfetch", NULL };
            execv(ff_argv[0], ff_argv);
            _exit(127);
        } else if (ff > 0) {
            int st = 0;
            waitpid(ff, &st, 0);
        }
    }

    if (!has_cmdline_flag("mochi.nogui=1") &&
        access("/dev/fb0", R_OK | W_OK) == 0 &&
        access("/usr/bin/mochi-desktop", X_OK) == 0) {
        pid_t gui = fork();
        if (gui == 0) {
            setsid();
            char *gargv[] = { "/usr/bin/mochi-desktop", NULL };
            execv(gargv[0], gargv);
            perror("execv /usr/bin/mochi-desktop");
            _exit(127);
        }
    }

    for (;;) {
        pid_t pid = fork();
        if (pid == 0) {
            setsid();
            char *argv[] = { "/usr/bin/bash", "--login", NULL };
            execv(argv[0], argv);
            perror("execv /usr/bin/bash");
            _exit(127);
        } else if (pid > 0) {
            for (;;) {
                int status = 0;
                pid_t done = waitpid(-1, &status, 0);
                if (done == pid) break;
                if (done < 0 && errno != EINTR) break;
            }
            printf("\ninit: shell exited — respawning /usr/bin/bash...\n");
            fflush(stdout);
            sleep(1);
        } else {
            perror("fork");
            sleep(2);
        }
    }
    return 0;
}
EOF
  "${TARGET}-gcc" -O2 -Wall -o "${SYSROOT}/init" "${BUILD_DIR}/init.c"
  chmod 0755 "${SYSROOT}/init"

  # Strip debug symbols to shrink rootfs/toolchain and speed up compression dramatically
  if [[ "${KEEP_DEBUG}" != "1" ]]; then
    log "Stripping debug symbols from sysroot & toolchain (set KEEP_DEBUG=1 to keep)..."
    local tstrip="${TOOLCHAIN_DIR}/bin/${TARGET}-strip"
    if [[ -x "${tstrip}" ]]; then
      find "${SYSROOT}" -path "${SYSROOT}/System/Library/Kernel/Firmware" -prune -o \
        -type f -perm -0111 ! -name '*.so*' ! -name '*.o' ! -name '*.a' ! -name 'vmlinuz*' -print0 \
        | xargs -0 -r -P "${JOBS}" "${tstrip}" --strip-unneeded 2>/dev/null || true
      find "${SYSROOT}" -path "${SYSROOT}/System/Library/Kernel/Firmware" -prune -o \
        -type f -name '*.so*' ! -name 'ld-*.so*' -print0 \
        | xargs -0 -r -P "${JOBS}" "${tstrip}" --strip-debug 2>/dev/null || true
      find "${SYSROOT}" -path "${SYSROOT}/System/Library/Kernel/Firmware" -prune -o \
        -type f -name '*.a' -print0 \
        | xargs -0 -r -P "${JOBS}" "${tstrip}" --strip-debug 2>/dev/null || true
    fi
    if command -v strip &>/dev/null; then
      find "${TOOLCHAIN_DIR}/bin" "${TOOLCHAIN_DIR}/libexec" -type f -perm -0111 -print0 2>/dev/null \
        | xargs -0 -r -P "${JOBS}" strip --strip-unneeded 2>/dev/null || true
    fi
  fi

  log "Sysroot layout & /init finalized ✓"
  mark_done "finalize-layout"
}

# =============================================================================
#  STEP 24 — Create compressed tar.xz artifacts (multi-threaded xz -T0)
# =============================================================================
step_create_artifacts() {
  step "STEP 24 — Creating ${DISTRO_NAME} release tarballs (parallel xz -T0)"
  is_done "artifacts" && { info "Already done — skipping."; return 0; }

  mkdir -p "${ARTIFACTS_DIR}/release"
  local DATE_TAG
  DATE_TAG="$(date +%Y%m%d)"
  local ROOTFS_ARTIFACT="${ARTIFACTS_DIR}/release/${DISTRO_SLUG}-rootfs-${TARGET}-${DATE_TAG}.tar.xz"
  local TOOLCHAIN_ARTIFACT="${ARTIFACTS_DIR}/release/${DISTRO_SLUG}-toolchain-${TARGET}-${DATE_TAG}.tar.xz"

  log "Packing rootfs (XZ_OPT=-T0 -3): ${ROOTFS_ARTIFACT}"
  XZ_OPT="-T0 -3" tar -C "${SYSROOT}" --numeric-owner -cJf "${ROOTFS_ARTIFACT}" .

  if [[ "${SKIP_TOOLCHAIN_TARBALL}" != "1" ]]; then
    log "Packing toolchain (XZ_OPT=-T0 -3): ${TOOLCHAIN_ARTIFACT}"
    XZ_OPT="-T0 -3" tar -C "${TOOLCHAIN_DIR}" --numeric-owner -cJf "${TOOLCHAIN_ARTIFACT}" .
  else
    info "SKIP_TOOLCHAIN_TARBALL=1 — skipping toolchain tarball."
  fi

  log "Tarball artifacts complete ✓"
  mark_done "artifacts"
}

# =============================================================================
#  STEP 25 — Build Bootable Hybrid BIOS + UEFI Live ISO
# =============================================================================
step_build_iso() {
  if [[ "${BUILD_ISO}" != "1" ]]; then
    info "BUILD_ISO=0 — skipping ISO build."
    return 0
  fi

  step "STEP 25 — Building Bootable ${DISTRO_NAME} Live ISO (BIOS + UEFI)"
  is_done "build-iso" && { info "Already done — skipping."; return 0; }

  need_cmd cpio
  need_cmd xorriso
  local GRUB_MKRESCUE=""
  for cmd in grub-mkrescue grub2-mkrescue; do
    if command -v "${cmd}" &>/dev/null; then
      GRUB_MKRESCUE="${cmd}"
      break
    fi
  done
  [[ -n "${GRUB_MKRESCUE}" ]] || die "grub-mkrescue / grub2-mkrescue not found — install grub tools."

  mkdir -p "${ARTIFACTS_DIR}/release"
  local DATE_TAG
  DATE_TAG="$(date +%Y%m%d)"
  local ISO_STAGING="${BUILD_DIR}/iso-root"
  local ISO_BASENAME="${DISTRO_SLUG}-${TARGET}-${DATE_TAG}"
  local ISO_LABEL="${DISTRO_NAME}"
  if [[ -n "${ISO_NAME}" ]]; then
    ISO_BASENAME="${ISO_NAME}"
    ISO_LABEL="${ISO_NAME}"
  fi
  local ISO_ARTIFACT="${ARTIFACTS_DIR}/release/${ISO_BASENAME}.iso"

  rm -rf "${ISO_STAGING}"
  mkdir -p "${ISO_STAGING}/boot/grub"

  # 1. Obtain kernel:
  #    - For x86_64: reuse prebuilt vmlinuz from mcrootfs.tar.xz unless BUILD_KERNEL=1 or missing
  #    - For 32-bit x86 (i386/i586/i686) or other non-x86_64 arches: compile a matching native kernel
  local KERNEL_IMG="${SYSROOT}/System/Library/Kernel/vmlinuz"
  local NEED_KERNEL_BUILD="${BUILD_KERNEL}"
  if [[ "${TARGET_ARCH}" != "x86_64" ]] || [[ ! -f "${KERNEL_IMG}" ]]; then
    NEED_KERNEL_BUILD="1"
  fi
  if [[ "${NEED_KERNEL_BUILD}" == "1" ]]; then
    log "Compiling Linux ${VER_LINUX} kernel for ARCH=${KERNEL_BUILD_ARCH} (${JOBS} jobs)..."
    local KSRC="${SOURCES_DIR}/linux-${VER_LINUX}"
    local KBLD="${BUILD_DIR}/linux-kernel"
    mkdir -p "${KBLD}"
    make -C "${KSRC}" ARCH="${KERNEL_BUILD_ARCH}" mrproper >"${KBLD}/mrproper.log" 2>&1
    local DEFCONFIG="defconfig"
    [[ "${KERNEL_BUILD_ARCH}" == "i386" ]] && DEFCONFIG="i386_defconfig"
    make -C "${KSRC}" O="${KBLD}" ARCH="${KERNEL_BUILD_ARCH}" CROSS_COMPILE="${TARGET}-" "${DEFCONFIG}" >"${KBLD}/defconfig.log" 2>&1
    "${KSRC}/scripts/config" --file "${KBLD}/.config" \
      --disable MODULES \
      --disable DEBUG_INFO \
      --disable DEBUG_INFO_DWARF_TOOLCHAIN_DEFAULT \
      --disable DEBUG_INFO_BTF \
      --enable BINFMT_ELF \
      --enable DEVTMPFS \
      --enable DEVTMPFS_MOUNT \
      --enable TMPFS \
      --enable PROC_FS \
      --enable SYSFS \
      --enable ISO9660_FS \
      --enable JOLIET \
      --enable ZISOFS \
      --enable SCSI \
      --enable BLK_DEV_SD \
      --enable BLK_DEV_SR \
      --enable BLK_DEV_LOOP \
      --enable ATA \
      --enable ATA_SFF \
      --enable ATA_BMDMA \
      --enable ATA_PIIX \
      --enable SATA_AHCI \
      --enable VIRTIO \
      --enable VIRTIO_PCI \
      --enable VIRTIO_BLK \
      --enable SCSI_VIRTIO \
      --enable SERIAL_8250 \
      --enable SERIAL_8250_CONSOLE \
      --enable TTY \
      --enable VT \
      --enable VT_CONSOLE \
      --enable FB \
      --enable FB_VESA \
      --enable FRAMEBUFFER_CONSOLE \
      --enable EXT4_FS \
      --enable VFAT_FS \
      --enable OVERLAY_FS \
      --enable FW_LOADER \
      --enable FW_LOADER_COMPRESS \
      --enable FW_LOADER_COMPRESS_XZ \
      --enable FW_LOADER_COMPRESS_ZSTD
    make -C "${KSRC}" O="${KBLD}" ARCH="${KERNEL_BUILD_ARCH}" CROSS_COMPILE="${TARGET}-" olddefconfig >"${KBLD}/olddefconfig.log" 2>&1
    make -C "${KSRC}" O="${KBLD}" ARCH="${KERNEL_BUILD_ARCH}" CROSS_COMPILE="${TARGET}-" -j"${JOBS}" bzImage >"${KBLD}/build.log" 2>&1
    KERNEL_IMG="${KBLD}/arch/x86/boot/bzImage"
  else
    log "Using prebuilt kernel from rootfs template: ${KERNEL_IMG}"
  fi

  # 2. Populate ISO root directly with sysroot (preserves Rock Ridge symlinks & works even when kernel has CONFIG_BLK_DEV_INITRD disabled)
  log "Copying sysroot into ISO staging tree..."
  cp -a "${SYSROOT}/." "${ISO_STAGING}/"
  mkdir -p "${ISO_STAGING}/boot/grub" "${ISO_STAGING}/dev" "${ISO_STAGING}/proc" "${ISO_STAGING}/sys" "${ISO_STAGING}/run"
  cp -fv "${KERNEL_IMG}" "${ISO_STAGING}/boot/vmlinuz"
  if [[ -f "${ISO_STAGING}/System/Library/Kernel/vmlinuz" ]]; then
    ln -sfn /boot/vmlinuz "${ISO_STAGING}/System/Library/Kernel/vmlinuz"
  fi

  # 3. Write GRUB boot configuration (enables 1280x720x32 VBE/GOP framebuffer for mochi-desktop)
  cat > "${ISO_STAGING}/boot/grub/grub.cfg" << EOF
insmod all_video
insmod gfxterm
set gfxmode=1280x720x32,1024x768x32,1024x768x24,auto
set gfxpayload=1280x720x32,1024x768x32,1024x768x24,auto
set timeout=3
set default=0

menuentry "${ISO_LABEL} Desktop (Graphical)" {
    set gfxpayload=1280x720x32,1024x768x32,1024x768x24,auto
    linux /boot/vmlinuz root=/dev/sr0 rootfstype=iso9660 ro init=/init console=tty0 console=ttyS0,115200
}

menuentry "${ISO_LABEL} Shell Only (Text / Serial)" {
    set gfxpayload=text
    linux /boot/vmlinuz root=/dev/sr0 rootfstype=iso9660 ro init=/init mochi.nogui=1 console=tty0 console=ttyS0,115200
}
EOF

  # 4. Generate hybrid BIOS + UEFI ISO with Rock Ridge permissions & symlinks
  log "Generating ISO via ${GRUB_MKRESCUE} -> ${ISO_ARTIFACT}"
  "${GRUB_MKRESCUE}" -o "${ISO_ARTIFACT}" "${ISO_STAGING}" -- -volid "${ISO_VOLUME_ID}" \
    >"${BUILD_DIR}/iso-build.log" 2>&1

  [[ -s "${ISO_ARTIFACT}" ]] || die "ISO generation produced an empty or missing file: ${ISO_ARTIFACT}"

  if [[ -n "${ISO_OUT_DIR}" ]]; then
    mkdir -p "${ISO_OUT_DIR}"
    cp -fv "${ISO_ARTIFACT}" "${ISO_OUT_DIR}/"
  fi

  log "Bootable ISO complete ✓ : ${ISO_ARTIFACT} ($(du -h "${ISO_ARTIFACT}" | cut -f1))"
  mark_done "build-iso"
}

# =============================================================================
#  Main Execution
# =============================================================================
main() {
  prompt_project_dir
  setup_dirs
  setup_host_compilers
  banner

  run_step "1-init-workspace"   step_init_workspace
  run_step "2-install-deps"     step_install_deps
  run_step "3-download"         step_download
  run_step "4-extract"          step_extract
  run_step "5-prepare-env"      step_prepare_env
  run_step "5b-rootfs-template" step_rootfs_template
  run_step "6-linux-headers"    step_linux_headers
  run_step "7-binutils-stage1"  step_binutils_stage1
  run_step "8-gcc-stage1"       step_gcc_stage1
  run_step "9-glibc-headers"    step_glibc_headers
  run_step "9b-libgcc"          step_libgcc
  run_step "10-glibc-full"      step_glibc_full
  run_step "11-gcc-stage2"      step_gcc_stage2
  run_step "12-ncurses"         step_ncurses
  run_step "13-readline"        step_readline
  run_step "14-bash"            step_bash
  run_step "15-22-userland"     step_userland_parallel
  run_step "22b-fastfetch"      step_fastfetch
  run_step "22c-linux-firmware" step_linux_firmware
  run_step "22d-mochi-desktop"  step_mochi_desktop
  run_step "22e-system-fonts"   step_system_fonts
  run_step "23-finalize-layout" step_finalize_layout
  run_step "24-artifacts"       step_create_artifacts
  run_step "25-build-iso"       step_build_iso

  print_timings

  step "🎉 ${DISTRO_NAME} Toolchain, RootFS & Bootable ISO Build Complete! 🎉"
  log "Project Directory : ${PROJECT_DIR}"
  log "Sysroot           : ${SYSROOT}"
  log "Cross-tools       : ${TOOLCHAIN_DIR}"
  log "Release Artifacts : ${ARTIFACTS_DIR}/release"
}

main "$@"
