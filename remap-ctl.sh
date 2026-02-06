#!/usr/bin/env bash
# remap-ctl.sh — CLI for remap-ctl Linux key remapper
# Commands: set, remove, list, restart, install, uninstall

set -euo pipefail

SERVICE_NAME="remap-ctl"
BINARY_PATH="/usr/local/bin/remap-ctl"
SERVICE_FILE="/etc/systemd/system/remap-ctl.service"
UDEV_RULE="/etc/udev/rules.d/99-remap-ctl.rules"
CONFIG_DIR="${HOME}/.config/remap-ctl"
CONFIG_FILE="${CONFIG_DIR}/config.json"
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

# ── Helpers ──────────────────────────────────────────────────────────

die() { echo "error: $*" >&2; exit 1; }

require_jq() {
    command -v jq >/dev/null 2>&1 || die "jq is required but not installed. Install with: sudo apt install jq"
}

ensure_config() {
    if [[ ! -f "$CONFIG_FILE" ]]; then
        mkdir -p "$CONFIG_DIR"
        cat > "$CONFIG_FILE" <<'JSON'
{
  "device": "auto",
  "mappings": []
}
JSON
        echo "Created default config at ${CONFIG_FILE}"
    fi
}

# evdev keycode → human-readable name (common keys)
keyname() {
    local code="$1"
    case "$code" in
        1) echo "KEY_ESC" ;;
        2) echo "KEY_1" ;;
        3) echo "KEY_2" ;;
        4) echo "KEY_3" ;;
        5) echo "KEY_4" ;;
        6) echo "KEY_5" ;;
        7) echo "KEY_6" ;;
        8) echo "KEY_7" ;;
        9) echo "KEY_8" ;;
        10) echo "KEY_9" ;;
        11) echo "KEY_0" ;;
        12) echo "KEY_MINUS" ;;
        13) echo "KEY_EQUAL" ;;
        14) echo "KEY_BACKSPACE" ;;
        15) echo "KEY_TAB" ;;
        16) echo "KEY_Q" ;;
        17) echo "KEY_W" ;;
        18) echo "KEY_E" ;;
        19) echo "KEY_R" ;;
        20) echo "KEY_T" ;;
        21) echo "KEY_Y" ;;
        22) echo "KEY_U" ;;
        23) echo "KEY_I" ;;
        24) echo "KEY_O" ;;
        25) echo "KEY_P" ;;
        26) echo "KEY_LEFTBRACE" ;;
        27) echo "KEY_RIGHTBRACE" ;;
        28) echo "KEY_ENTER" ;;
        29) echo "KEY_LEFTCTRL" ;;
        30) echo "KEY_A" ;;
        31) echo "KEY_S" ;;
        32) echo "KEY_D" ;;
        33) echo "KEY_F" ;;
        34) echo "KEY_G" ;;
        35) echo "KEY_H" ;;
        36) echo "KEY_J" ;;
        37) echo "KEY_K" ;;
        38) echo "KEY_L" ;;
        39) echo "KEY_SEMICOLON" ;;
        40) echo "KEY_APOSTROPHE" ;;
        41) echo "KEY_GRAVE" ;;
        42) echo "KEY_LEFTSHIFT" ;;
        43) echo "KEY_BACKSLASH" ;;
        44) echo "KEY_Z" ;;
        45) echo "KEY_X" ;;
        46) echo "KEY_C" ;;
        47) echo "KEY_V" ;;
        48) echo "KEY_B" ;;
        49) echo "KEY_N" ;;
        50) echo "KEY_M" ;;
        51) echo "KEY_COMMA" ;;
        52) echo "KEY_DOT" ;;
        53) echo "KEY_SLASH" ;;
        54) echo "KEY_RIGHTSHIFT" ;;
        56) echo "KEY_LEFTALT" ;;
        57) echo "KEY_SPACE" ;;
        58) echo "KEY_CAPSLOCK" ;;
        59) echo "KEY_F1" ;;
        60) echo "KEY_F2" ;;
        61) echo "KEY_F3" ;;
        62) echo "KEY_F4" ;;
        63) echo "KEY_F5" ;;
        64) echo "KEY_F6" ;;
        65) echo "KEY_F7" ;;
        66) echo "KEY_F8" ;;
        67) echo "KEY_F9" ;;
        68) echo "KEY_F10" ;;
        87) echo "KEY_F11" ;;
        88) echo "KEY_F12" ;;
        96) echo "KEY_KPENTER" ;;
        97) echo "KEY_RIGHTCTRL" ;;
        100) echo "KEY_RIGHTALT" ;;
        102) echo "KEY_HOME" ;;
        103) echo "KEY_UP" ;;
        104) echo "KEY_PAGEUP" ;;
        105) echo "KEY_LEFT" ;;
        106) echo "KEY_RIGHT" ;;
        107) echo "KEY_END" ;;
        108) echo "KEY_DOWN" ;;
        109) echo "KEY_PAGEDOWN" ;;
        110) echo "KEY_INSERT" ;;
        111) echo "KEY_DELETE" ;;
        125) echo "KEY_LEFTMETA" ;;
        126) echo "KEY_RIGHTMETA" ;;
        *) echo "KEY_${code}" ;;
    esac
}

# ── Commands ─────────────────────────────────────────────────────────

cmd_set() {
    # remap-ctl.sh set <from> <to> [--<mod> passthrough ...]
    [[ $# -ge 2 ]] || die "usage: remap-ctl.sh set <from-keycode> <to-keycode> [--<modifier> passthrough ...]"

    require_jq
    ensure_config

    local from_code="$1"
    local to_code="$2"
    shift 2

    # Parse modifier flags
    local modifiers="{}"
    while [[ $# -gt 0 ]]; do
        case "$1" in
            --ctrl|--shift|--alt|--super)
                local mod_name="${1#--}"
                [[ $# -ge 2 ]] || die "missing value for $1"
                modifiers=$(echo "$modifiers" | jq --arg k "$mod_name" --arg v "$2" '. + {($k): $v}')
                shift 2
                ;;
            --mod)
                # --mod ctrl passthrough  (alternative syntax)
                [[ $# -ge 3 ]] || die "usage: --mod <name> <value>"
                modifiers=$(echo "$modifiers" | jq --arg k "$2" --arg v "$3" '. + {($k): $v}')
                shift 3
                ;;
            *)
                die "unknown option: $1"
                ;;
        esac
    done

    # Build new mapping object
    local new_mapping
    if [[ "$modifiers" == "{}" ]]; then
        new_mapping=$(jq -n --argjson from "$from_code" --argjson to "$to_code" \
            '{from: $from, to: $to}')
    else
        new_mapping=$(jq -n --argjson from "$from_code" --argjson to "$to_code" --argjson mods "$modifiers" \
            '{from: $from, to: $to, modifiers: $mods}')
    fi

    # Upsert: remove existing mapping with same 'from', add new one
    local tmp
    tmp=$(mktemp)
    jq --argjson from "$from_code" --argjson mapping "$new_mapping" \
        '.mappings = [.mappings[] | select(.from != $from)] + [$mapping]' \
        "$CONFIG_FILE" > "$tmp" && mv "$tmp" "$CONFIG_FILE"

    local from_name to_name
    from_name=$(keyname "$from_code")
    to_name=$(keyname "$to_code")
    echo "Mapping set: ${from_name} (${from_code}) → ${to_name} (${to_code})"

    # Restart service if active
    if systemctl is-active --quiet "$SERVICE_NAME" 2>/dev/null; then
        sudo systemctl restart "$SERVICE_NAME"
        echo "Service restarted."
    fi
}

cmd_remove() {
    [[ $# -ge 1 ]] || die "usage: remap-ctl.sh remove <from-keycode>"

    require_jq
    ensure_config

    local from_code="$1"

    local count
    count=$(jq --argjson from "$from_code" '[.mappings[] | select(.from == $from)] | length' "$CONFIG_FILE")
    [[ "$count" -gt 0 ]] || die "no mapping found for keycode ${from_code}"

    local tmp
    tmp=$(mktemp)
    jq --argjson from "$from_code" \
        '.mappings = [.mappings[] | select(.from != $from)]' \
        "$CONFIG_FILE" > "$tmp" && mv "$tmp" "$CONFIG_FILE"

    local from_name
    from_name=$(keyname "$from_code")
    echo "Removed mapping for ${from_name} (${from_code})"

    # Restart service if active
    if systemctl is-active --quiet "$SERVICE_NAME" 2>/dev/null; then
        sudo systemctl restart "$SERVICE_NAME"
        echo "Service restarted."
    fi
}

cmd_list() {
    require_jq
    ensure_config

    local count
    count=$(jq '.mappings | length' "$CONFIG_FILE")

    if [[ "$count" -eq 0 ]]; then
        echo "No mappings configured."
        return
    fi

    echo "Current key mappings:"
    echo "──────────────────────────────────────────────────"

    jq -r '.mappings[] | "\(.from)\t\(.to)\t\(.modifiers // {} | to_entries | map("\(.key)=\(.value)") | join(", "))"' "$CONFIG_FILE" |
    while IFS=$'\t' read -r from to mods; do
        local from_name to_name
        from_name=$(keyname "$from")
        to_name=$(keyname "$to")
        printf "  %-20s → %-20s" "${from_name} (${from})" "${to_name} (${to})"
        if [[ -n "$mods" ]]; then
            printf "  [%s]" "$mods"
        fi
        echo
    done

    echo "──────────────────────────────────────────────────"
    echo "Config: ${CONFIG_FILE}"
}

cmd_restart() {
    if ! systemctl is-active --quiet "$SERVICE_NAME" 2>/dev/null; then
        echo "Service is not running. Starting..."
        sudo systemctl start "$SERVICE_NAME"
    else
        sudo systemctl restart "$SERVICE_NAME"
    fi
    echo "Service restarted."
    systemctl status "$SERVICE_NAME" --no-pager
}

cmd_install() {
    echo "=== remap-ctl installer ==="
    echo

    # Check dependencies
    for dep in gcc jq make; do
        if ! command -v "$dep" >/dev/null 2>&1; then
            die "${dep} is required. Install with: sudo apt install ${dep}"
        fi
    done
    echo "[ok] Dependencies: gcc, jq, make"

    # Compile
    echo "[..] Compiling..."
    make -C "$SCRIPT_DIR" clean all
    echo "[ok] Compiled"

    # Install binary
    echo "[..] Installing binary to ${BINARY_PATH}..."
    sudo install -Dm755 "${SCRIPT_DIR}/remap-ctl" "$BINARY_PATH"
    echo "[ok] Binary installed"

    # Install udev rule
    echo "[..] Installing udev rule..."
    sudo cp "${SCRIPT_DIR}/99-remap-ctl.rules" "$UDEV_RULE"
    sudo udevadm control --reload-rules
    sudo udevadm trigger
    echo "[ok] udev rule installed"

    # Create config
    ensure_config
    echo "[ok] Config at ${CONFIG_FILE}"

    # Install systemd service (templated with current user)
    echo "[..] Installing systemd service..."
    local current_user
    current_user=$(whoami)

    # Generate service file with actual user
    cat > /tmp/remap-ctl.service <<EOF
[Unit]
Description=remap-ctl key remapper daemon
After=systemd-udev-settle.service
Wants=systemd-udev-settle.service

[Service]
Type=simple
ExecStart=${BINARY_PATH} ${CONFIG_FILE}
Restart=on-failure
RestartSec=3
Nice=-10
User=${current_user}
SupplementaryGroups=input

[Install]
WantedBy=multi-user.target
EOF
    sudo mv /tmp/remap-ctl.service "$SERVICE_FILE"
    echo "[ok] systemd service installed"

    # Add user to input group if needed
    if ! groups | grep -qw input; then
        echo "[..] Adding ${current_user} to input group..."
        sudo usermod -aG input "$current_user"
        echo "[ok] Added to input group (may need to log out/in)"
    else
        echo "[ok] User already in input group"
    fi

    # Enable and start service
    sudo systemctl daemon-reload
    sudo systemctl enable "$SERVICE_NAME"
    echo "[ok] Service enabled"

    echo
    echo "=== Installation complete ==="
    echo
    echo "Next steps:"
    echo "  1. Add mappings:  ./remap-ctl.sh set 102 53 --ctrl passthrough"
    echo "  2. List mappings: ./remap-ctl.sh list"
    echo "  3. Start service: sudo systemctl start remap-ctl"
    echo
    echo "Note: If you were just added to the input group, log out and back in first."
}

cmd_uninstall() {
    echo "=== remap-ctl uninstaller ==="
    echo

    # Stop and disable service
    if systemctl is-active --quiet "$SERVICE_NAME" 2>/dev/null; then
        echo "[..] Stopping service..."
        sudo systemctl stop "$SERVICE_NAME"
        echo "[ok] Service stopped"
    fi

    if systemctl is-enabled --quiet "$SERVICE_NAME" 2>/dev/null; then
        echo "[..] Disabling service..."
        sudo systemctl disable "$SERVICE_NAME"
        echo "[ok] Service disabled"
    fi

    # Remove service file
    if [[ -f "$SERVICE_FILE" ]]; then
        echo "[..] Removing service file..."
        sudo rm -f "$SERVICE_FILE"
        sudo systemctl daemon-reload
        echo "[ok] Service file removed"
    fi

    # Remove udev rule
    if [[ -f "$UDEV_RULE" ]]; then
        echo "[..] Removing udev rule..."
        sudo rm -f "$UDEV_RULE"
        sudo udevadm control --reload-rules
        echo "[ok] udev rule removed"
    fi

    # Remove binary
    if [[ -f "$BINARY_PATH" ]]; then
        echo "[..] Removing binary..."
        sudo rm -f "$BINARY_PATH"
        echo "[ok] Binary removed"
    fi

    # Remove config
    if [[ -d "$CONFIG_DIR" ]]; then
        read -rp "Remove config directory ${CONFIG_DIR}? [y/N] " answer
        if [[ "$answer" =~ ^[Yy]$ ]]; then
            rm -rf "$CONFIG_DIR"
            echo "[ok] Config removed"
        else
            echo "[--] Config kept at ${CONFIG_DIR}"
        fi
    fi

    echo
    echo "=== Uninstall complete ==="
}

# ── Usage ────────────────────────────────────────────────────────────

usage() {
    cat <<EOF
remap-ctl — Linux evdev key remapper

Usage: remap-ctl.sh <command> [args...]

Commands:
  set <from> <to> [--<mod> passthrough]   Add or update a key mapping
  remove <from>                            Remove a key mapping
  list                                     Show all mappings
  restart                                  Restart the remapper service
  install                                  Compile and install everything
  uninstall                                Remove everything

Examples:
  remap-ctl.sh set 102 53 --ctrl passthrough
    Maps KEY_HOME (102) → KEY_SLASH (53), Ctrl+Home passes through

  remap-ctl.sh remove 102
    Removes the KEY_HOME mapping

  remap-ctl.sh list
    Shows all configured mappings with key names

Key reference:
  102 = KEY_HOME       107 = KEY_END        104 = KEY_PAGEUP
  109 = KEY_PAGEDOWN   53  = KEY_SLASH      111 = KEY_DELETE
  110 = KEY_INSERT     14  = KEY_BACKSPACE

  Full list: /usr/include/linux/input-event-codes.h
EOF
}

# ── Main ─────────────────────────────────────────────────────────────

[[ $# -ge 1 ]] || { usage; exit 1; }

case "$1" in
    set)      shift; cmd_set "$@" ;;
    remove)   shift; cmd_remove "$@" ;;
    list)     cmd_list ;;
    restart)  cmd_restart ;;
    install)  cmd_install ;;
    uninstall) cmd_uninstall ;;
    -h|--help|help) usage ;;
    *)        die "unknown command: $1. Run with --help for usage." ;;
esac
