#!/bin/bash
# Verify and apply a BeamEdge server update package.
#
# The update replaces beamedge/server, beamedge/version.json, the updater files
# under beamedge/scripts/update/, the startup scripts
# beamedge/scripts/runtime/run_server.sh, beamedge/scripts/runtime/beamedge_power_mode.sh
# and beamedge/scripts/runtime/beamedge_fpga_standby.sh,
# xdma.ko, fftw3/ and rknpu2/.
# It also partially replaces beamedge/configs/array_config.json: the package
# beam_forming_array.format and beam_forming_array.info sections are installed
# while the installed beam_forming_array.array geometry is preserved.
# In --force mode it also replaces beamedge/configs/hardware/fpga_config.json.
# In systemd mode, /etc/systemd/system/beamedge-server.service is atomically
# refreshed when it differs from the rendered package template. Other configs,
# the model and systemd drop-ins are not replaced. Backup directories are kept
# as .update/backup-<timestamp>-<from_version>.bak and only the two most recent
# .bak directories are retained after a successful update.
#
# If the package contains a newer apply_update.sh / beamedge-update-tool, the
# installed updater re-executes the package updater after verification so the
# new updater logic takes effect in the same update transaction.
#
# JSON parsing/writing, config comparison, version checks and SHA-256 are
# implemented by the companion C++ helper beamedge-update-tool in this directory;
# this script only handles tar extraction and process/service orchestration.
#
# Usage:
#   sudo bash scripts/update/apply_update.sh --verify --package FILE --sha256 HASH [--force]
#   sudo bash scripts/update/apply_update.sh --apply  --package FILE --sha256 HASH [--force]

set -u -o pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
if [ -n "${BEAMEDGE_UPDATER_ROOT:-}" ]; then
    BEAMEDGE_ROOT="${BEAMEDGE_UPDATER_ROOT}"
else
    BEAMEDGE_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
fi
cd "${BEAMEDGE_ROOT}" || exit 1

HELPER="${BEAMEDGE_UPDATER_HELPER:-${SCRIPT_DIR}/beamedge-update-tool}"
STATE_FILE="${BEAMEDGE_ROOT}/update_state.json"
STAGING_ROOT="${BEAMEDGE_ROOT}/.update"
SELF_UPGRADE_TMPDIR="${BEAMEDGE_SELF_UPGRADE_TMPDIR:-}"
PID_FILE="/run/beamedge.pid"
UPDATER_PID_FILE="/run/beamedge-updater.pid"
SERVICE_NAME="beamedge-server"
UPDATER_SERVICE_NAME="beamedge-updater"
SERVICE_FILE="/etc/systemd/system/${SERVICE_NAME}.service"
UPDATER_SERVICE_FILE="/etc/systemd/system/${UPDATER_SERVICE_NAME}.service"
UPDATER_BIN_NAME="beamedge-updater"

ACTION=""
PACKAGE=""
EXPECTED_SHA256=""
FROM_VERSION=""
TARGET_JSON=""
FORCE=0
APPLY_ACTIVE=0
APPLY_FINALIZED=0
HAD_UPDATER_BINARY=0
HAD_RUN_UPDATER=0
HAD_UPDATER_SERVICE_UNIT=0
UPDATER_SERVICE_CHANGED=0

usage()
{
    cat <<EOF
Usage: $0 --verify|--apply --package FILE --sha256 HASH [--force]

Options:
  --verify          Validate the package against the installed server
  --apply           Validate, stop the server, replace files and restart
  --package FILE    Release tarball (BeamEdge-Server-<version>-aarch64.tar.gz)
  --sha256 HASH     Expected SHA-256 of the tarball
  --force           Skip the hardware config equality check and replace
                    configs/hardware/fpga_config.json as well
  -h, --help        Show this help
EOF
}

while [ $# -gt 0 ]; do
    case "$1" in
        --verify) ACTION="verify"; shift ;;
        --apply) ACTION="apply"; shift ;;
        --force) FORCE=1; shift ;;
        --package)
            [ $# -ge 2 ] || { echo "Missing value for --package" >&2; exit 2; }
            PACKAGE="$2"; shift 2 ;;
        --sha256)
            [ $# -ge 2 ] || { echo "Missing value for --sha256" >&2; exit 2; }
            EXPECTED_SHA256="$2"; shift 2 ;;
        -h|--help) usage; exit 0 ;;
        *) echo "Unknown option: $1" >&2; usage >&2; exit 2 ;;
    esac
done

die()
{
    echo "ERROR: $*" >&2
    exit 1
}

log()
{
    echo "[update] $*"
}

cleanup_self_upgrade_tmp()
{
    if [ -n "${SELF_UPGRADE_TMPDIR}" ]; then
        rm -rf -- "${SELF_UPGRADE_TMPDIR}" 2>/dev/null || true
    fi
}

trap cleanup_self_upgrade_tmp EXIT

write_state()
{
    local state="$1"
    local message="$2"
    local target_json="${3:-}"
    local args=(--file "${STATE_FILE}" --state "${state}" --root "${BEAMEDGE_ROOT}" --message "${message}")
    if [ -n "${FROM_VERSION}" ]; then
        args+=(--from-version "${FROM_VERSION}")
    fi
    if [ -n "${target_json}" ]; then
        args+=(--target-json "${target_json}")
    fi
    mkdir -p "${STAGING_ROOT}" 2>/dev/null || true
    "${HELPER}" write-state "${args[@]}" || true
}

replace_file()
{
    local src="$1"
    local dst="$2"
    local mode="$3"
    local tmp
    tmp="$(mktemp "${STAGING_ROOT}/replace.XXXXXX")" || return 1
    if ! cp -f "${src}" "${tmp}" || ! chmod "${mode}" "${tmp}" || ! mv -f "${tmp}" "${dst}"; then
        rm -f "${tmp}"
        return 1
    fi
    return 0
}

replace_dir()
{
    local src="$1"
    local dst="$2"
    local tmp_new tmp_old
    tmp_new="$(mktemp -d "${STAGING_ROOT}/dirnew.XXXXXX")" || return 1
    tmp_old="$(mktemp -d "${STAGING_ROOT}/dirold.XXXXXX")" || { rm -rf "${tmp_new}"; return 1; }
    rmdir "${tmp_old}" 2>/dev/null || true
    if ! cp -a "${src}/." "${tmp_new}/"; then
        rm -rf "${tmp_new}" "${tmp_old}"
        return 1
    fi
    if [ -e "${dst}" ]; then
        if ! mv "${dst}" "${tmp_old}"; then
            rm -rf "${tmp_new}" "${tmp_old}"
            return 1
        fi
    fi
    if ! mv "${tmp_new}" "${dst}"; then
        if [ -e "${tmp_old}" ]; then
            mv "${tmp_old}" "${dst}" 2>/dev/null || true
        fi
        rm -rf "${tmp_new}"
        return 1
    fi
    rm -rf "${tmp_old}"
    return 0
}

render_service_unit()
{
    local template="$1"
    local out="$2"
    local escaped_root
    escaped_root="$(printf '%s' "${BEAMEDGE_ROOT}" | sed 's/[\\&|]/\\&/g')" || return 1
    sed "s|@BEAMEDGE_DIR@|${escaped_root}|g" "${template}" > "${out}"
}

replace_service_unit_file()
{
    local src="$1"
    local target="$2"
    local dir tmp
    dir="$(dirname "${target}")"
    tmp="$(mktemp "${dir}/.$(basename "${target}").XXXXXX")" || return 1
    if ! cp -f "${src}" "${tmp}" || ! chmod 0644 "${tmp}" || ! mv -f "${tmp}" "${target}"; then
        rm -f "${tmp}"
        return 1
    fi
    return 0
}

replace_service_unit()
{
    replace_service_unit_file "$1" "${SERVICE_FILE}"
}

restore_service_unit_file()
{
    local backup="$1"
    local target="$2"
    [ -f "${backup}" ] || return 0
    replace_service_unit_file "${backup}" "${target}" || return 1
    if command -v systemctl >/dev/null 2>&1; then
        systemctl daemon-reload >/dev/null 2>&1 || return 1
    fi
    return 0
}

restore_service_unit()
{
    restore_service_unit_file "$1" "${SERVICE_FILE}"
}

verify_package()
{
    local package="$1"
    local expected_sha="$2"

    [ -f "${package}" ] || die "package not found: ${package}"
    [ -n "${expected_sha}" ] || die "SHA-256 is required"
    [ -x "${HELPER}" ] || die "update helper not found: ${HELPER}"

    "${HELPER}" verify-sha256 --file "${package}" --sha256 "${expected_sha}" || return 1

    local list_file="${STAGING_ROOT}/tar-list.txt"
    mkdir -p "${STAGING_ROOT}" || die "cannot create ${STAGING_ROOT}"
    tar -tzf "${package}" > "${list_file}" 2>/dev/null || { rm -f "${list_file}"; die "invalid tar.gz package"; }
    if grep -Ev '^beamedge(/|$)' "${list_file}" | grep -q .; then
        rm -f "${list_file}"
        die "package contains paths outside beamedge/"
    fi
    if grep -Eq '(^|/)\.\.(/|$)' "${list_file}"; then
        rm -f "${list_file}"
        die "package contains unsafe path"
    fi
    grep -qx 'beamedge/server' "${list_file}" || { rm -f "${list_file}"; die "package missing beamedge/server"; }
    grep -qx 'beamedge/beamedge-updater' "${list_file}" || { rm -f "${list_file}"; die "package missing beamedge/beamedge-updater"; }
    grep -qx 'beamedge/version.json' "${list_file}" || { rm -f "${list_file}"; die "package missing beamedge/version.json"; }
    grep -qx 'beamedge/configs/array_config.json' "${list_file}" || { rm -f "${list_file}"; die "package missing beamedge/configs/array_config.json"; }
    grep -qx 'beamedge/scripts/update/apply_update.sh' "${list_file}" || { rm -f "${list_file}"; die "package missing beamedge/scripts/update/apply_update.sh"; }
    grep -qx 'beamedge/scripts/update/beamedge-update-tool' "${list_file}" || { rm -f "${list_file}"; die "package missing beamedge/scripts/update/beamedge-update-tool"; }
    grep -qx 'beamedge/scripts/runtime/run_server.sh' "${list_file}" || { rm -f "${list_file}"; die "package missing beamedge/scripts/runtime/run_server.sh"; }
    grep -qx 'beamedge/scripts/runtime/run_updater.sh' "${list_file}" || { rm -f "${list_file}"; die "package missing beamedge/scripts/runtime/run_updater.sh"; }
    grep -qx 'beamedge/scripts/runtime/beamedge_power_mode.sh' "${list_file}" || { rm -f "${list_file}"; die "package missing beamedge/scripts/runtime/beamedge_power_mode.sh"; }
    grep -qx 'beamedge/scripts/runtime/beamedge_fpga_standby.sh' "${list_file}" || { rm -f "${list_file}"; die "package missing beamedge/scripts/runtime/beamedge_fpga_standby.sh"; }
    grep -qx 'beamedge/scripts/setup/beamedge-server.service.template' "${list_file}" || { rm -f "${list_file}"; die "package missing beamedge/scripts/setup/beamedge-server.service.template"; }
    grep -qx 'beamedge/scripts/setup/beamedge-updater.service.template' "${list_file}" || { rm -f "${list_file}"; die "package missing beamedge/scripts/setup/beamedge-updater.service.template"; }
    grep -qx 'beamedge/xdma.ko' "${list_file}" || { rm -f "${list_file}"; die "package missing beamedge/xdma.ko"; }
    grep -Eq '^beamedge/fftw3/.' "${list_file}" || { rm -f "${list_file}"; die "package missing beamedge/fftw3 files"; }
    grep -Eq '^beamedge/rknpu2/.' "${list_file}" || { rm -f "${list_file}"; die "package missing beamedge/rknpu2 files"; }
    rm -f "${list_file}"

    local tmp_dir
    tmp_dir="$(mktemp -d "${STAGING_ROOT}/verify.XXXXXX")" || die "cannot create temporary directory"
    if ! tar -xzf "${package}" -C "${tmp_dir}" --no-same-owner beamedge/version.json beamedge/configs 2>/dev/null; then
        rm -rf "${tmp_dir}"
        die "cannot extract version.json/configs from package"
    fi

    local helper_args=(verify-package --root "${BEAMEDGE_ROOT}" --extracted "${tmp_dir}")
    if [ "${FORCE}" -eq 1 ]; then
        helper_args+=(--force)
    fi
    if ! "${HELPER}" "${helper_args[@]}"; then
        rm -rf "${tmp_dir}"
        return 1
    fi

    rm -rf "${tmp_dir}"
    log "package verified"
    return 0
}

upgrade_updater_if_needed()
{
    local action="$1"
    if [ "${BEAMEDGE_SELF_UPGRADED:-0}" = "1" ]; then
        return 0
    fi
    mkdir -p "${STAGING_ROOT}" || die "cannot create ${STAGING_ROOT}"
    local tmp_dir
    tmp_dir="$(mktemp -d "${STAGING_ROOT}/updater.XXXXXX")" || die "cannot create updater temp directory"
    if ! tar -xzf "${PACKAGE}" -C "${tmp_dir}" --no-same-owner \
            beamedge/scripts/update/apply_update.sh \
            beamedge/scripts/update/beamedge-update-tool 2>/dev/null; then
        rm -rf "${tmp_dir}"
        log "package has no extractable updater; keeping installed updater"
        return 0
    fi
    local new_script="${tmp_dir}/beamedge/scripts/update/apply_update.sh"
    local new_helper="${tmp_dir}/beamedge/scripts/update/beamedge-update-tool"
    if [ ! -f "${new_script}" ] || [ ! -f "${new_helper}" ] ||
       ! bash -n "${new_script}" ||
       ! chmod 0755 "${new_script}" "${new_helper}" 2>/dev/null ||
       ! "${new_helper}" --help >/dev/null 2>&1; then
        rm -rf "${tmp_dir}"
        die "invalid updater script/helper in package"
    fi
    local installed_script="${BEAMEDGE_ROOT}/scripts/update/apply_update.sh"
    local installed_helper="${BEAMEDGE_ROOT}/scripts/update/beamedge-update-tool"
    if cmp -s "${new_script}" "${installed_script}" && cmp -s "${new_helper}" "${installed_helper}"; then
        rm -rf "${tmp_dir}"
        return 0
    fi
    log "package contains updated updater; re-executing package updater"
    SELF_UPGRADE_TMPDIR="${tmp_dir}"
    export BEAMEDGE_SELF_UPGRADED=1
    export BEAMEDGE_UPDATER_ROOT="${BEAMEDGE_ROOT}"
    export BEAMEDGE_UPDATER_HELPER="${new_helper}"
    export BEAMEDGE_SELF_UPGRADE_TMPDIR="${tmp_dir}"
    local args=(--package "${PACKAGE}" --sha256 "${EXPECTED_SHA256}")
    if [ "${FORCE}" -eq 1 ]; then
        args+=(--force)
    fi
    if [ "${action}" = "verify" ]; then
        exec bash "${new_script}" --verify "${args[@]}"
    fi
    exec bash "${new_script}" --apply "${args[@]}"
}

is_systemd_mode()
{
    if command -v systemctl >/dev/null 2>&1 &&
       { systemctl is-active --quiet "${SERVICE_NAME}" 2>/dev/null ||
         systemctl is-active --quiet "${UPDATER_SERVICE_NAME}" 2>/dev/null; }; then
        return 0
    fi
    return 1
}

stop_server()
{
    local mode="$1"
    if [ "${mode}" = "systemd" ]; then
        systemctl stop "${SERVICE_NAME}" >/dev/null 2>&1 || return 1
        for _ in $(seq 1 20); do
            systemctl is-active --quiet "${SERVICE_NAME}" 2>/dev/null || return 0
            sleep 0.5
        done
        return 1
    fi

    local pid=""
    if [ -f "${PID_FILE}" ]; then
        pid="$(cat "${PID_FILE}" 2>/dev/null || true)"
    fi
    if [ -n "${pid}" ] && kill -0 "${pid}" 2>/dev/null; then
        if [ -r "/proc/${pid}/cmdline" ] &&
           ! tr '\0' ' ' < "/proc/${pid}/cmdline" | grep -q "server"; then
            pid=""
        fi
    fi
    if [ -z "${pid}" ] && command -v pgrep >/dev/null 2>&1; then
        pid="$(pgrep -f "server --server-config" 2>/dev/null | head -n 1 || true)"
    fi
    if [ -n "${pid}" ] && kill -0 "${pid}" 2>/dev/null; then
        kill -TERM "${pid}" 2>/dev/null || true
        for _ in $(seq 1 20); do
            kill -0 "${pid}" 2>/dev/null || break
            sleep 0.5
        done
        if kill -0 "${pid}" 2>/dev/null; then
            kill -KILL "${pid}" 2>/dev/null || true
        fi
    fi
    return 0
}

start_server()
{
    local mode="$1"
    if [ "${mode}" = "systemd" ]; then
        systemctl start "${SERVICE_NAME}" >/dev/null 2>&1 || return 1
        return 0
    fi
    mkdir -p "${STAGING_ROOT}" 2>/dev/null || true
    if command -v setsid >/dev/null 2>&1; then
        ( cd "${BEAMEDGE_ROOT}" && setsid bash "${BEAMEDGE_ROOT}/scripts/runtime/run_server.sh" \
            >"${STAGING_ROOT}/server.log" 2>&1 < /dev/null & )
    else
        ( cd "${BEAMEDGE_ROOT}" && nohup bash "${BEAMEDGE_ROOT}/scripts/runtime/run_server.sh" \
            >"${STAGING_ROOT}/server.log" 2>&1 < /dev/null & )
    fi
    return 0
}

stop_updater()
{
    local mode="$1"
    if [ "${mode}" = "systemd" ]; then
        systemctl stop "${UPDATER_SERVICE_NAME}" >/dev/null 2>&1 || true
        for _ in $(seq 1 20); do
            systemctl is-active --quiet "${UPDATER_SERVICE_NAME}" 2>/dev/null || return 0
            sleep 0.5
        done
        return 1
    fi
    local pid=""
    if [ -f "${UPDATER_PID_FILE}" ]; then
        pid="$(cat "${UPDATER_PID_FILE}" 2>/dev/null || true)"
    fi
    if [ -z "${pid}" ] && command -v pgrep >/dev/null 2>&1; then
        pid="$(pgrep -f "beamedge-updater --root" 2>/dev/null | head -n 1 || true)"
    fi
    if [ -n "${pid}" ] && kill -0 "${pid}" 2>/dev/null; then
        if [ -r "/proc/${pid}/cmdline" ] &&
           ! tr '\0' ' ' < "/proc/${pid}/cmdline" | grep -q "beamedge-updater"; then
            pid=""
        fi
    fi
    if [ -n "${pid}" ] && kill -0 "${pid}" 2>/dev/null; then
        kill -TERM "${pid}" 2>/dev/null || true
        for _ in $(seq 1 20); do
            kill -0 "${pid}" 2>/dev/null || break
            sleep 0.5
        done
        if kill -0 "${pid}" 2>/dev/null; then
            kill -KILL "${pid}" 2>/dev/null || true
        fi
    fi
    rm -f "${UPDATER_PID_FILE}" 2>/dev/null || true
    return 0
}

start_updater()
{
    local mode="$1"
    if [ "${mode}" = "systemd" ]; then
        systemctl start "${UPDATER_SERVICE_NAME}" >/dev/null 2>&1 || return 1
        return 0
    fi
    if [ ! -f "${BEAMEDGE_ROOT}/${UPDATER_BIN_NAME}" ] ||
       [ ! -f "${BEAMEDGE_ROOT}/scripts/runtime/run_updater.sh" ]; then
        return 1
    fi
    mkdir -p "${STAGING_ROOT}" 2>/dev/null || true
    if command -v setsid >/dev/null 2>&1; then
        ( cd "${BEAMEDGE_ROOT}" && setsid bash "${BEAMEDGE_ROOT}/scripts/runtime/run_updater.sh" \
            >"${STAGING_ROOT}/updater.log" 2>&1 < /dev/null & )
    else
        ( cd "${BEAMEDGE_ROOT}" && nohup bash "${BEAMEDGE_ROOT}/scripts/runtime/run_updater.sh" \
            >"${STAGING_ROOT}/updater.log" 2>&1 < /dev/null & )
    fi
    return 0
}

get_update_port()
{
    local port=""
    if [ -x "${HELPER}" ]; then
        port="$("${HELPER}" get-update-port --root "${BEAMEDGE_ROOT}" 2>/dev/null || true)"
    fi
    if ! [[ "${port}" =~ ^[0-9]+$ ]]; then
        port="$(sed -n 's/.*"update-port"[[:space:]]*:[[:space:]]*"\([0-9][0-9]*\)".*/\1/p' \
            "${BEAMEDGE_ROOT}/configs/server_config.json" 2>/dev/null | head -n 1)"
    fi
    [ -n "${port}" ] || port="8081"
    printf '%s\n' "${port}"
}

server_pid()
{
    local mode="$1"
    local pid=""
    if [ "${mode}" = "systemd" ]; then
        pid="$(systemctl show -p MainPID --value "${SERVICE_NAME}" 2>/dev/null || true)"
    elif [ -f "${PID_FILE}" ]; then
        pid="$(cat "${PID_FILE}" 2>/dev/null || true)"
    fi
    printf '%s\n' "${pid}"
}

updater_pid()
{
    local mode="$1"
    local pid=""
    if [ "${mode}" = "systemd" ]; then
        pid="$(systemctl show -p MainPID --value "${UPDATER_SERVICE_NAME}" 2>/dev/null || true)"
    elif [ -f "${UPDATER_PID_FILE}" ]; then
        pid="$(cat "${UPDATER_PID_FILE}" 2>/dev/null || true)"
    fi
    printf '%s\n' "${pid}"
}

server_healthy()
{
    local mode="$1"
    local port
    port="$("${HELPER}" get-port --root "${BEAMEDGE_ROOT}" 2>/dev/null || echo 8080)"
    if [ "${mode}" = "systemd" ]; then
        systemctl is-active --quiet "${SERVICE_NAME}" 2>/dev/null || return 1
    else
        local pid=""
        [ -f "${PID_FILE}" ] && pid="$(cat "${PID_FILE}" 2>/dev/null || true)"
        if [ -z "${pid}" ] || ! kill -0 "${pid}" 2>/dev/null; then
            return 1
        fi
    fi
    if command -v timeout >/dev/null 2>&1; then
        timeout 1 bash -c "exec 3<>/dev/tcp/127.0.0.1/${port}" >/dev/null 2>&1 || return 1
    fi
    return 0
}

updater_healthy()
{
    local mode="$1"
    local port
    port="$(get_update_port)"
    if [ "${mode}" = "systemd" ]; then
        systemctl is-active --quiet "${UPDATER_SERVICE_NAME}" 2>/dev/null || return 1
    else
        local pid=""
        [ -f "${UPDATER_PID_FILE}" ] && pid="$(cat "${UPDATER_PID_FILE}" 2>/dev/null || true)"
        if [ -z "${pid}" ] || ! kill -0 "${pid}" 2>/dev/null; then
            return 1
        fi
    fi
    if command -v timeout >/dev/null 2>&1; then
        timeout 1 bash -c "exec 3<>/dev/tcp/127.0.0.1/${port}" >/dev/null 2>&1 || return 1
    fi
    return 0
}

wait_healthy()
{
    local mode="$1"
    local stability="${BEAMEDGE_HEALTH_STABILITY_SECONDS:-5}"
    local i spid upid spid2 upid2
    for i in $(seq 1 30); do
        if server_healthy "${mode}" && updater_healthy "${mode}"; then
            spid="$(server_pid "${mode}")"
            upid="$(updater_pid "${mode}")"
            if [ -z "${spid}" ] || [ "${spid}" = "0" ] ||
               [ -z "${upid}" ] || [ "${upid}" = "0" ]; then
                sleep 1
                continue
            fi
            sleep "${stability}"
            spid2="$(server_pid "${mode}")"
            upid2="$(updater_pid "${mode}")"
            if server_healthy "${mode}" && updater_healthy "${mode}" &&
               [ "${spid}" = "${spid2}" ] && [ "${upid}" = "${upid2}" ]; then
                return 0
            fi
            return 1
        fi
        sleep 1
    done
    return 1
}

rollback_server()
{
    local mode="$1"
    local backup_dir="$2"
    local had_version_json="$3"
    local had_fpga_config="${4:-0}"
    local had_array_config="${5:-0}"
    stop_server "${mode}" || true
    stop_updater "${mode}" || true
    cp -p "${backup_dir}/server" "${BEAMEDGE_ROOT}/server" 2>/dev/null || true
    chmod 0755 "${BEAMEDGE_ROOT}/server" 2>/dev/null || true
    if [ "${had_version_json}" -eq 1 ]; then
        cp -p "${backup_dir}/version.json" "${BEAMEDGE_ROOT}/version.json" 2>/dev/null || true
    else
        rm -f "${BEAMEDGE_ROOT}/version.json"
    fi
    if [ "${had_fpga_config}" -eq 1 ]; then
        cp -p "${backup_dir}/configs/hardware/fpga_config.json" \
            "${BEAMEDGE_ROOT}/configs/hardware/fpga_config.json" 2>/dev/null || true
    fi
    if [ "${had_array_config}" -eq 1 ]; then
        cp -p "${backup_dir}/configs/array_config.json" \
            "${BEAMEDGE_ROOT}/configs/array_config.json" 2>/dev/null || true
    else
        rm -f "${BEAMEDGE_ROOT}/configs/array_config.json" 2>/dev/null || true
    fi
    if [ -f "${backup_dir}/scripts/update/apply_update.sh" ]; then
        replace_file "${backup_dir}/scripts/update/apply_update.sh" \
            "${BEAMEDGE_ROOT}/scripts/update/apply_update.sh" 0755 || true
    fi
    if [ -f "${backup_dir}/scripts/update/beamedge-update-tool" ]; then
        replace_file "${backup_dir}/scripts/update/beamedge-update-tool" \
            "${BEAMEDGE_ROOT}/scripts/update/beamedge-update-tool" 0755 || true
    fi
    if [ -f "${backup_dir}/scripts/runtime/run_server.sh" ]; then
        replace_file "${backup_dir}/scripts/runtime/run_server.sh" \
            "${BEAMEDGE_ROOT}/scripts/runtime/run_server.sh" 0755 || true
    fi
    if [ -f "${backup_dir}/scripts/runtime/beamedge_power_mode.sh" ]; then
        replace_file "${backup_dir}/scripts/runtime/beamedge_power_mode.sh" \
            "${BEAMEDGE_ROOT}/scripts/runtime/beamedge_power_mode.sh" 0755 || true
    else
        rm -f "${BEAMEDGE_ROOT}/scripts/runtime/beamedge_power_mode.sh" 2>/dev/null || true
    fi
    if [ -f "${backup_dir}/scripts/runtime/beamedge_fpga_standby.sh" ]; then
        replace_file "${backup_dir}/scripts/runtime/beamedge_fpga_standby.sh" \
            "${BEAMEDGE_ROOT}/scripts/runtime/beamedge_fpga_standby.sh" 0755 || true
    else
        rm -f "${BEAMEDGE_ROOT}/scripts/runtime/beamedge_fpga_standby.sh" 2>/dev/null || true
    fi
    if [ "${HAD_RUN_UPDATER}" -eq 1 ] && [ -f "${backup_dir}/scripts/runtime/run_updater.sh" ]; then
        replace_file "${backup_dir}/scripts/runtime/run_updater.sh" \
            "${BEAMEDGE_ROOT}/scripts/runtime/run_updater.sh" 0755 || true
    else
        rm -f "${BEAMEDGE_ROOT}/scripts/runtime/run_updater.sh" 2>/dev/null || true
    fi
    if [ "${HAD_UPDATER_BINARY}" -eq 1 ] && [ -f "${backup_dir}/beamedge-updater" ]; then
        replace_file "${backup_dir}/beamedge-updater" "${BEAMEDGE_ROOT}/beamedge-updater" 0755 || true
    else
        rm -f "${BEAMEDGE_ROOT}/beamedge-updater" 2>/dev/null || true
    fi
    if [ -f "${backup_dir}/xdma.ko" ]; then
        replace_file "${backup_dir}/xdma.ko" "${BEAMEDGE_ROOT}/xdma.ko" 0644 || true
    fi
    if [ -d "${backup_dir}/fftw3" ]; then
        replace_dir "${backup_dir}/fftw3" "${BEAMEDGE_ROOT}/fftw3" || true
    fi
    if [ -d "${backup_dir}/rknpu2" ]; then
        replace_dir "${backup_dir}/rknpu2" "${BEAMEDGE_ROOT}/rknpu2" || true
    fi
    if [ "${HAD_UPDATER_SERVICE_UNIT}" -eq 1 ] && [ -f "${backup_dir}/${UPDATER_SERVICE_NAME}.service" ]; then
        restore_service_unit_file "${backup_dir}/${UPDATER_SERVICE_NAME}.service" "${UPDATER_SERVICE_FILE}" || true
    else
        if command -v systemctl >/dev/null 2>&1; then
            systemctl disable "${UPDATER_SERVICE_NAME}.service" >/dev/null 2>&1 || true
        fi
        rm -f "${UPDATER_SERVICE_FILE}" 2>/dev/null || true
        if command -v systemctl >/dev/null 2>&1; then
            systemctl daemon-reload >/dev/null 2>&1 || true
        fi
    fi
    if [ -f "${backup_dir}/${SERVICE_NAME}.service" ]; then
        restore_service_unit "${backup_dir}/${SERVICE_NAME}.service" || true
    fi
    start_server "${mode}" || true
    if [ "${HAD_UPDATER_BINARY}" -eq 1 ] || [ "${HAD_UPDATER_SERVICE_UNIT}" -eq 1 ]; then
        start_updater "${mode}" || true
    fi
}

pcie_xilinx_present()
{
    local vendor
    for vendor in /sys/bus/pci/devices/*/vendor; do
        [ -r "${vendor}" ] || continue
        if [ "$(cat "${vendor}" 2>/dev/null)" = "0x10ee" ]; then
            return 0
        fi
    done
    return 1
}

ensure_pcie_visible()
{
    if pcie_xilinx_present; then
        return 0
    fi
    if [ -w /sys/bus/pci/rescan ]; then
        log "Xilinx PCIe device not detected; rescanning PCIe bus"
        echo 1 > /sys/bus/pci/rescan 2>/dev/null || true
        for _ in $(seq 1 20); do
            if pcie_xilinx_present; then
                return 0
            fi
            sleep 0.1
        done
    fi
    return 1
}

prune_backups()
{
    local old_backups=""
    old_backups="$(ls -1dt "${STAGING_ROOT}"/*.bak 2>/dev/null | tail -n +3 || true)"
    [ -n "${old_backups}" ] || return 0
    while IFS= read -r old_backup; do
        [ -n "${old_backup}" ] || continue
        [ -d "${old_backup}" ] || continue
        rm -rf -- "${old_backup}" 2>/dev/null || true
    done <<< "${old_backups}"
    return 0
}

reboot_for_forced_update()
{
    local target_json="$1"
    local message="$2"
    APPLY_FINALIZED=1
    prune_backups
    if command -v systemctl >/dev/null 2>&1 && systemctl is-enabled --quiet "${SERVICE_NAME}" 2>/dev/null; then
        write_state "success" "${message}" "${target_json}"
        sync
        log "rebooting system"
        systemctl reboot >/dev/null 2>&1 || reboot || true
        return 0
    fi
    write_state "success" "forced update applied; reboot required" "${target_json}"
    sync
    log "manual mode: automatic reboot skipped; start the server manually"
    return 0
}

on_apply_exit()
{
    if [ "${APPLY_ACTIVE}" -eq 1 ] && [ "${APPLY_FINALIZED}" -eq 0 ]; then
        write_state "failed" "updater exited before completing" "${TARGET_JSON}"
    fi
    cleanup_self_upgrade_tmp
}

apply_update()
{
    local package="$1"
    local expected_sha="$2"
    local mode="manual"
    APPLY_ACTIVE=1
    APPLY_FINALIZED=0
    trap on_apply_exit EXIT

    verify_package "${package}" "${expected_sha}" || return 1
    upgrade_updater_if_needed apply

    FROM_VERSION="$("${HELPER}" get-version --root "${BEAMEDGE_ROOT}" 2>/dev/null || true)"
    if [ -z "${FROM_VERSION}" ]; then
        FROM_VERSION="unknown"
    fi

    mkdir -p "${STAGING_ROOT}" || die "cannot create ${STAGING_ROOT}"
    local lock_file="${STAGING_ROOT}/lock"
    if command -v flock >/dev/null 2>&1; then
        exec 9>"${lock_file}"
        if ! flock -n 9; then
            APPLY_ACTIVE=0
            die "another update is already running"
        fi
    fi

    if is_systemd_mode; then
        mode="systemd"
    fi
    log "restart mode: ${mode}"

    local work_dir
    work_dir="$(mktemp -d "${STAGING_ROOT}/apply.XXXXXX")" || die "cannot create temporary directory"
    local extract_files=(beamedge/server beamedge/beamedge-updater beamedge/version.json \
        beamedge/configs/array_config.json \
        beamedge/scripts/update/apply_update.sh beamedge/scripts/update/beamedge-update-tool \
        beamedge/scripts/runtime/run_server.sh beamedge/scripts/runtime/run_updater.sh \
        beamedge/scripts/runtime/beamedge_power_mode.sh \
        beamedge/scripts/runtime/beamedge_fpga_standby.sh \
        beamedge/scripts/setup/beamedge-server.service.template \
        beamedge/scripts/setup/beamedge-updater.service.template \
        beamedge/xdma.ko beamedge/fftw3 beamedge/rknpu2)
    if [ "${FORCE}" -eq 1 ]; then
        extract_files+=(beamedge/configs/hardware/fpga_config.json)
    fi
    if ! tar -xzf "${package}" -C "${work_dir}" --no-same-owner "${extract_files[@]}" 2>/dev/null; then
        rm -rf "${work_dir}"
        die "cannot extract update files from package"
    fi
    local update_script_src="${work_dir}/beamedge/scripts/update/apply_update.sh"
    local update_helper_src="${work_dir}/beamedge/scripts/update/beamedge-update-tool"
    local run_script_src="${work_dir}/beamedge/scripts/runtime/run_server.sh"
    local run_updater_src="${work_dir}/beamedge/scripts/runtime/run_updater.sh"
    local power_mode_src="${work_dir}/beamedge/scripts/runtime/beamedge_power_mode.sh"
    local fpga_standby_src="${work_dir}/beamedge/scripts/runtime/beamedge_fpga_standby.sh"
    local updater_src="${work_dir}/beamedge/beamedge-updater"
    local service_template_src="${work_dir}/beamedge/scripts/setup/beamedge-server.service.template"
    local updater_service_template_src="${work_dir}/beamedge/scripts/setup/beamedge-updater.service.template"
    local desired_service_unit="${work_dir}/${SERVICE_NAME}.service"
    local desired_updater_service_unit="${work_dir}/${UPDATER_SERVICE_NAME}.service"
    local xdma_src="${work_dir}/beamedge/xdma.ko"
    local fftw_dir_src="${work_dir}/beamedge/fftw3"
    local rknpu_dir_src="${work_dir}/beamedge/rknpu2"
    local array_config_src="${work_dir}/beamedge/configs/array_config.json"
    local merged_array_config="${work_dir}/array_config.json.merged"
    [ -f "${work_dir}/beamedge/server" ] || { rm -rf "${work_dir}"; die "package missing server"; }
    [ -f "${updater_src}" ] || { rm -rf "${work_dir}"; die "package missing beamedge-updater"; }
    [ -f "${work_dir}/beamedge/version.json" ] || { rm -rf "${work_dir}"; die "package missing version.json"; }
    [ -f "${array_config_src}" ] || { rm -rf "${work_dir}"; die "package missing configs/array_config.json"; }
    [ -f "${update_script_src}" ] || { rm -rf "${work_dir}"; die "package missing update script"; }
    [ -f "${update_helper_src}" ] || { rm -rf "${work_dir}"; die "package missing update helper"; }
    [ -f "${run_script_src}" ] || { rm -rf "${work_dir}"; die "package missing run_server.sh"; }
    [ -f "${run_updater_src}" ] || { rm -rf "${work_dir}"; die "package missing run_updater.sh"; }
    [ -f "${power_mode_src}" ] || { rm -rf "${work_dir}"; die "package missing beamedge_power_mode.sh"; }
    [ -f "${fpga_standby_src}" ] || { rm -rf "${work_dir}"; die "package missing beamedge_fpga_standby.sh"; }
    [ -f "${service_template_src}" ] || { rm -rf "${work_dir}"; die "package missing service unit template"; }
    [ -f "${updater_service_template_src}" ] || { rm -rf "${work_dir}"; die "package missing updater service unit template"; }
    [ -f "${xdma_src}" ] || { rm -rf "${work_dir}"; die "package missing xdma.ko"; }
    [ -d "${fftw_dir_src}" ] || { rm -rf "${work_dir}"; die "package missing fftw3"; }
    [ -d "${rknpu_dir_src}" ] || { rm -rf "${work_dir}"; die "package missing rknpu2"; }
    if [ "${FORCE}" -eq 1 ] && [ ! -f "${work_dir}/beamedge/configs/hardware/fpga_config.json" ]; then
        rm -rf "${work_dir}"
        die "package missing configs/hardware/fpga_config.json"
    fi
    chmod 0755 "${work_dir}/beamedge/server" "${updater_src}" "${update_script_src}" "${update_helper_src}" "${run_script_src}" "${run_updater_src}" "${power_mode_src}" "${fpga_standby_src}"
    if ! bash -n "${update_script_src}" ||
       ! bash -n "${run_script_src}" ||
       ! bash -n "${run_updater_src}" ||
       ! bash -n "${power_mode_src}" ||
       ! bash -n "${fpga_standby_src}" ||
       ! "${update_helper_src}" --help >/dev/null 2>&1 ||
       ! "${updater_src}" --help >/dev/null 2>&1; then
        rm -rf "${work_dir}"
        die "invalid update script/helper/updater in package"
    fi
    if ! render_service_unit "${service_template_src}" "${desired_service_unit}" ||
       [ ! -s "${desired_service_unit}" ] ||
       grep -q '@BEAMEDGE_DIR@' "${desired_service_unit}"; then
        rm -rf "${work_dir}"
        die "invalid systemd service unit template in package"
    fi
    if ! render_service_unit "${updater_service_template_src}" "${desired_updater_service_unit}" ||
       [ ! -s "${desired_updater_service_unit}" ] ||
       grep -q '@BEAMEDGE_DIR@' "${desired_updater_service_unit}"; then
        rm -rf "${work_dir}"
        die "invalid updater systemd service unit template in package"
    fi
    if ! "${update_helper_src}" merge-array-config \
            --installed "${BEAMEDGE_ROOT}/configs/array_config.json" \
            --package "${array_config_src}" \
            --output "${merged_array_config}"; then
        rm -rf "${work_dir}"
        die "cannot merge configs/array_config.json"
    fi
    local target_json="${work_dir}/beamedge/version.json"
    TARGET_JSON="${target_json}"

    local backup_timestamp backup_base backup_dir
    backup_timestamp="$(date +%Y%m%d-%H%M%S)"
    backup_base="${STAGING_ROOT}/backup-${backup_timestamp}-${FROM_VERSION}"
    backup_dir="${backup_base}.bak"
    if [ -e "${backup_dir}" ]; then
        backup_dir="${backup_base}-$$.bak"
    fi
    mkdir -p "${backup_dir}" || die "cannot create backup directory"
    cp -p "${BEAMEDGE_ROOT}/server" "${backup_dir}/server" || { rm -rf "${work_dir}"; die "cannot back up server"; }
    local had_version_json=0
    if [ -f "${BEAMEDGE_ROOT}/version.json" ]; then
        cp -p "${BEAMEDGE_ROOT}/version.json" "${backup_dir}/version.json" || { rm -rf "${work_dir}"; die "cannot back up version.json"; }
        had_version_json=1
    fi
    mkdir -p "${backup_dir}/configs" || { rm -rf "${work_dir}"; die "cannot create config backup directory"; }
    local had_array_config=0
    if [ -f "${BEAMEDGE_ROOT}/configs/array_config.json" ]; then
        cp -p "${BEAMEDGE_ROOT}/configs/array_config.json" \
            "${backup_dir}/configs/array_config.json" || { rm -rf "${work_dir}"; die "cannot back up array config"; }
        had_array_config=1
    fi
    local had_fpga_config=0
    if [ "${FORCE}" -eq 1 ]; then
        mkdir -p "${backup_dir}/configs/hardware" || { rm -rf "${work_dir}"; die "cannot create hardware config backup directory"; }
        if [ -f "${BEAMEDGE_ROOT}/configs/hardware/fpga_config.json" ]; then
            cp -p "${BEAMEDGE_ROOT}/configs/hardware/fpga_config.json" \
                "${backup_dir}/configs/hardware/fpga_config.json" || { rm -rf "${work_dir}"; die "cannot back up hardware config"; }
            had_fpga_config=1
        fi
    fi
    local updater_backup_dir="${backup_dir}/scripts/update"
    mkdir -p "${updater_backup_dir}" || { rm -rf "${work_dir}"; die "cannot create update script backup directory"; }
    cp -p "${BEAMEDGE_ROOT}/scripts/update/apply_update.sh" "${updater_backup_dir}/apply_update.sh" || \
        { rm -rf "${work_dir}"; die "cannot back up update script"; }
    cp -p "${BEAMEDGE_ROOT}/scripts/update/beamedge-update-tool" "${updater_backup_dir}/beamedge-update-tool" || \
        { rm -rf "${work_dir}"; die "cannot back up update helper"; }
    chmod 0755 "${updater_backup_dir}/beamedge-update-tool" 2>/dev/null || true
    mkdir -p "${backup_dir}/scripts/runtime" || { rm -rf "${work_dir}"; die "cannot create runtime script backup directory"; }
    cp -p "${BEAMEDGE_ROOT}/scripts/runtime/run_server.sh" "${backup_dir}/scripts/runtime/run_server.sh" || \
        { rm -rf "${work_dir}"; die "cannot back up run_server.sh"; }
    if [ -f "${BEAMEDGE_ROOT}/scripts/runtime/beamedge_power_mode.sh" ]; then
        cp -p "${BEAMEDGE_ROOT}/scripts/runtime/beamedge_power_mode.sh" \
            "${backup_dir}/scripts/runtime/beamedge_power_mode.sh" || \
            { rm -rf "${work_dir}"; die "cannot back up beamedge_power_mode.sh"; }
    fi
    if [ -f "${BEAMEDGE_ROOT}/scripts/runtime/beamedge_fpga_standby.sh" ]; then
        cp -p "${BEAMEDGE_ROOT}/scripts/runtime/beamedge_fpga_standby.sh" \
            "${backup_dir}/scripts/runtime/beamedge_fpga_standby.sh" || \
            { rm -rf "${work_dir}"; die "cannot back up beamedge_fpga_standby.sh"; }
    fi
    HAD_UPDATER_BINARY=0
    if [ -f "${BEAMEDGE_ROOT}/${UPDATER_BIN_NAME}" ]; then
        cp -p "${BEAMEDGE_ROOT}/${UPDATER_BIN_NAME}" "${backup_dir}/${UPDATER_BIN_NAME}" || \
            { rm -rf "${work_dir}"; die "cannot back up beamedge-updater"; }
        HAD_UPDATER_BINARY=1
    fi
    HAD_RUN_UPDATER=0
    if [ -f "${BEAMEDGE_ROOT}/scripts/runtime/run_updater.sh" ]; then
        cp -p "${BEAMEDGE_ROOT}/scripts/runtime/run_updater.sh" "${backup_dir}/scripts/runtime/run_updater.sh" || \
            { rm -rf "${work_dir}"; die "cannot back up run_updater.sh"; }
        HAD_RUN_UPDATER=1
    fi
    cp -p "${BEAMEDGE_ROOT}/xdma.ko" "${backup_dir}/xdma.ko" || \
        { rm -rf "${work_dir}"; die "cannot back up xdma.ko"; }
    cp -a "${BEAMEDGE_ROOT}/fftw3" "${backup_dir}/fftw3" || \
        { rm -rf "${work_dir}"; die "cannot back up fftw3"; }
    cp -a "${BEAMEDGE_ROOT}/rknpu2" "${backup_dir}/rknpu2" || \
        { rm -rf "${work_dir}"; die "cannot back up rknpu2"; }
    local service_unit_changed=0
    if [ "${mode}" = "systemd" ] && [ -f "${SERVICE_FILE}" ]; then
        if ! cmp -s "${desired_service_unit}" "${SERVICE_FILE}"; then
            cp -p "${SERVICE_FILE}" "${backup_dir}/${SERVICE_NAME}.service" || \
                { rm -rf "${work_dir}"; die "cannot back up systemd service unit"; }
            service_unit_changed=1
        fi
    fi
    HAD_UPDATER_SERVICE_UNIT=0
    UPDATER_SERVICE_CHANGED=0
    if [ "${mode}" = "systemd" ]; then
        if [ -f "${UPDATER_SERVICE_FILE}" ]; then
            cp -p "${UPDATER_SERVICE_FILE}" "${backup_dir}/${UPDATER_SERVICE_NAME}.service" || \
                { rm -rf "${work_dir}"; die "cannot back up updater service unit"; }
            HAD_UPDATER_SERVICE_UNIT=1
            if ! cmp -s "${desired_updater_service_unit}" "${UPDATER_SERVICE_FILE}"; then
                UPDATER_SERVICE_CHANGED=1
            fi
        else
            UPDATER_SERVICE_CHANGED=1
        fi
    fi
    # Use the backed-up helper for the rest of this apply run.
    HELPER="${updater_backup_dir}/beamedge-update-tool"

    write_state "applying" "applying update" "${target_json}"

    # Give the running server a moment to send the UPDATE_RESULT response.
    sleep 2

    if ! stop_server "${mode}"; then
        start_server "${mode}" || true
        APPLY_FINALIZED=1
        write_state "failed" "failed to stop server" "${target_json}"
        rm -rf "${work_dir}"
        die "failed to stop server"
    fi
    if ! stop_updater "${mode}"; then
        start_server "${mode}" || true
        start_updater "${mode}" || true
        APPLY_FINALIZED=1
        write_state "failed" "failed to stop updater" "${target_json}"
        rm -rf "${work_dir}"
        die "failed to stop updater"
    fi

    log "replacing server and version.json"
    if ! cp -f "${work_dir}/beamedge/server" "${STAGING_ROOT}/server.new" || \
       ! mv -f "${STAGING_ROOT}/server.new" "${BEAMEDGE_ROOT}/server"; then
        start_server "${mode}" || true
        start_updater "${mode}" || true
        APPLY_FINALIZED=1
        write_state "failed" "failed to replace server" "${target_json}"
        rm -rf "${work_dir}"
        die "failed to replace server"
    fi
    chmod 0755 "${BEAMEDGE_ROOT}/server"
    if ! cp -f "${work_dir}/beamedge/version.json" "${STAGING_ROOT}/version.json.new" || \
       ! mv -f "${STAGING_ROOT}/version.json.new" "${BEAMEDGE_ROOT}/version.json"; then
        rollback_server "${mode}" "${backup_dir}" "${had_version_json}" "${had_fpga_config}" "${had_array_config}"
        APPLY_FINALIZED=1
        write_state "rolled_back" "failed to replace version.json" "${target_json}"
        rm -rf "${work_dir}"
        die "failed to replace version.json"
    fi
    chmod 0644 "${BEAMEDGE_ROOT}/version.json"
    if [ "${FORCE}" -eq 1 ]; then
        log "replacing configs/hardware/fpga_config.json"
        if ! cp -f "${work_dir}/beamedge/configs/hardware/fpga_config.json" "${STAGING_ROOT}/fpga_config.json.new" || \
           ! mv -f "${STAGING_ROOT}/fpga_config.json.new" "${BEAMEDGE_ROOT}/configs/hardware/fpga_config.json"; then
            rollback_server "${mode}" "${backup_dir}" "${had_version_json}" "${had_fpga_config}" "${had_array_config}"
            APPLY_FINALIZED=1
            write_state "rolled_back" "failed to replace hardware config; rolled back" "${target_json}"
            rm -rf "${work_dir}"
            die "failed to replace hardware config; rolled back"
        fi
        chmod 0644 "${BEAMEDGE_ROOT}/configs/hardware/fpga_config.json"
    fi
    log "updating configs/array_config.json (replace format/info, keep array geometry)"
    mkdir -p "${BEAMEDGE_ROOT}/configs" || {
        rollback_server "${mode}" "${backup_dir}" "${had_version_json}" "${had_fpga_config}" "${had_array_config}"
        APPLY_FINALIZED=1
        write_state "rolled_back" "failed to create configs directory; rolled back" "${target_json}"
        rm -rf "${work_dir}"
        die "failed to create configs directory; rolled back"
    }
    if ! replace_file "${merged_array_config}" \
                      "${BEAMEDGE_ROOT}/configs/array_config.json" 0644; then
        rollback_server "${mode}" "${backup_dir}" "${had_version_json}" "${had_fpga_config}" "${had_array_config}"
        APPLY_FINALIZED=1
        write_state "rolled_back" "failed to replace array config; rolled back" "${target_json}"
        rm -rf "${work_dir}"
        die "failed to replace array config; rolled back"
    fi
    log "replacing update scripts"
    if ! replace_file "${update_script_src}" \
                      "${BEAMEDGE_ROOT}/scripts/update/apply_update.sh" 0755 || \
       ! replace_file "${update_helper_src}" \
                      "${BEAMEDGE_ROOT}/scripts/update/beamedge-update-tool" 0755; then
        rollback_server "${mode}" "${backup_dir}" "${had_version_json}" "${had_fpga_config}" "${had_array_config}"
        APPLY_FINALIZED=1
        write_state "rolled_back" "failed to replace update scripts; rolled back" "${target_json}"
        rm -rf "${work_dir}"
        die "failed to replace update scripts; rolled back"
    fi
    log "replacing runtime files"
    if ! replace_file "${updater_src}" "${BEAMEDGE_ROOT}/${UPDATER_BIN_NAME}" 0755 || \
       ! replace_file "${run_script_src}" \
                      "${BEAMEDGE_ROOT}/scripts/runtime/run_server.sh" 0755 || \
       ! replace_file "${run_updater_src}" \
                      "${BEAMEDGE_ROOT}/scripts/runtime/run_updater.sh" 0755 || \
       ! replace_file "${power_mode_src}" \
                      "${BEAMEDGE_ROOT}/scripts/runtime/beamedge_power_mode.sh" 0755 || \
       ! replace_file "${fpga_standby_src}" \
                      "${BEAMEDGE_ROOT}/scripts/runtime/beamedge_fpga_standby.sh" 0755 || \
       ! replace_file "${xdma_src}" "${BEAMEDGE_ROOT}/xdma.ko" 0644 || \
       ! replace_dir "${fftw_dir_src}" "${BEAMEDGE_ROOT}/fftw3" || \
       ! replace_dir "${rknpu_dir_src}" "${BEAMEDGE_ROOT}/rknpu2"; then
        rollback_server "${mode}" "${backup_dir}" "${had_version_json}" "${had_fpga_config}" "${had_array_config}"
        APPLY_FINALIZED=1
        write_state "rolled_back" "failed to replace runtime files; rolled back" "${target_json}"
        rm -rf "${work_dir}"
        die "failed to replace runtime files; rolled back"
    fi
    if [ "${mode}" = "systemd" ] && { [ "${service_unit_changed}" -eq 1 ] || [ "${UPDATER_SERVICE_CHANGED}" -eq 1 ]; }; then
        log "updating systemd service units"
        if { [ "${service_unit_changed}" -eq 1 ] && ! replace_service_unit "${desired_service_unit}"; } || \
           { [ "${UPDATER_SERVICE_CHANGED}" -eq 1 ] && ! replace_service_unit_file "${desired_updater_service_unit}" "${UPDATER_SERVICE_FILE}"; } || \
           ! systemctl daemon-reload >/dev/null 2>&1; then
            rollback_server "${mode}" "${backup_dir}" "${had_version_json}" "${had_fpga_config}" "${had_array_config}"
            APPLY_FINALIZED=1
            write_state "rolled_back" "failed to update systemd service units; rolled back" "${target_json}"
            rm -rf "${work_dir}"
            die "failed to update systemd service units; rolled back"
        fi
    fi
    if [ "${mode}" = "systemd" ]; then
        systemctl enable "${UPDATER_SERVICE_NAME}.service" >/dev/null 2>&1 || true
    fi

    if [ "${FORCE}" -eq 1 ] && ! ensure_pcie_visible; then
        log "PCIe device is not enumerated after forced update; rebooting"
        reboot_for_forced_update "${target_json}" "forced update applied; rebooting"
        rm -rf "${work_dir}"
        return 0
    fi

    log "starting updater and server"
    if ! start_updater "${mode}"; then
        if [ "${FORCE}" -eq 1 ]; then
            log "starting updater failed after forced update; rebooting"
            stop_server "${mode}" || true
            stop_updater "${mode}" || true
            reboot_for_forced_update "${target_json}" "forced update applied; rebooting"
            rm -rf "${work_dir}"
            return 0
        fi
        log "starting updater failed; rolling back"
        start_server "${mode}" || true
        rollback_server "${mode}" "${backup_dir}" "${had_version_json}" "${had_fpga_config}" "${had_array_config}"
        APPLY_FINALIZED=1
        write_state "rolled_back" "failed to start updater; rolled back" "${target_json}"
        rm -rf "${work_dir}"
        die "failed to start updater; rolled back"
    fi
    if ! start_server "${mode}"; then
        if [ "${FORCE}" -eq 1 ]; then
            log "starting server failed after forced update; rebooting"
            stop_server "${mode}" || true
            stop_updater "${mode}" || true
            reboot_for_forced_update "${target_json}" "forced update applied; rebooting"
            rm -rf "${work_dir}"
            return 0
        fi
        log "starting server failed; rolling back"
        rollback_server "${mode}" "${backup_dir}" "${had_version_json}" "${had_fpga_config}" "${had_array_config}"
        APPLY_FINALIZED=1
        write_state "rolled_back" "failed to start server; rolled back" "${target_json}"
        rm -rf "${work_dir}"
        die "failed to start server; rolled back"
    fi

    if wait_healthy "${mode}"; then
        log "update applied"
        APPLY_FINALIZED=1
        write_state "success" "$([ "${FORCE}" -eq 1 ] && echo "forced update applied" || echo "update applied")" "${target_json}"
        rm -f "${STAGING_ROOT}/package.tar.gz" "${STAGING_ROOT}/package.meta"
        prune_backups
        rm -rf "${work_dir}"
        return 0
    fi

    if [ "${FORCE}" -eq 1 ]; then
        log "health check failed after forced update; rebooting"
        stop_server "${mode}" || true
        stop_updater "${mode}" || true
        reboot_for_forced_update "${target_json}" "forced update applied; rebooting"
        rm -rf "${work_dir}"
        return 0
    fi

    log "health check failed; rolling back"
    rollback_server "${mode}" "${backup_dir}" "${had_version_json}" "${had_fpga_config}" "${had_array_config}"
    APPLY_FINALIZED=1
    write_state "rolled_back" "health check failed; rolled back" "${target_json}"
    rm -rf "${work_dir}"
    die "update failed health check; rolled back"
}

if [ -z "${ACTION}" ]; then
    usage >&2
    exit 2
fi
if [ -z "${PACKAGE}" ]; then
    die "--package is required"
fi
if [ -z "${EXPECTED_SHA256}" ]; then
    die "--sha256 is required"
fi
if [ ! -x "${HELPER}" ]; then
    [ -f "${HELPER}" ] && chmod +x "${HELPER}" 2>/dev/null || true
fi
[ -x "${HELPER}" ] || die "update helper not found or not executable: ${HELPER}"

case "${ACTION}" in
    verify)
        verify_package "${PACKAGE}" "${EXPECTED_SHA256}" || exit 1
        upgrade_updater_if_needed verify
        ;;
    apply)
        apply_update "${PACKAGE}" "${EXPECTED_SHA256}" || exit 1
        ;;
    *)
        usage >&2
        exit 2
        ;;
esac
