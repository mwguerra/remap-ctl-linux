# remap-ctl-linux

Configurable evdev key remapper for Linux. Grabs a physical keyboard at the kernel input level and forwards events through a virtual keyboard, remapping keycodes according to a JSON config file.

Works across X11, Wayland, and TTY — truly system-wide.

## How It Works

1. Opens the physical keyboard at `/dev/input/eventX`
2. `EVIOCGRAB` — exclusive grab (other consumers no longer see original events)
3. Creates a virtual keyboard via `/dev/uinput`
4. Event loop: read → remap keycodes → forward through virtual device
5. Signal handler releases grab on SIGTERM/SIGINT

Since remapping happens at the **keycode level**, Shift is handled automatically by XKB. For example, `KEY_SLASH` produces `/` and `Shift+KEY_SLASH` produces `?`.

## Quick Start

```bash
# Install (compiles, sets up systemd + udev, creates config)
./remap-ctl.sh install

# Map Home key to / (Ctrl+Home passes through unchanged)
./remap-ctl.sh set 102 53 --ctrl passthrough

# List current mappings
./remap-ctl.sh list

# Remove a mapping
./remap-ctl.sh remove 102

# Uninstall everything
./remap-ctl.sh uninstall
```

## Requirements

- Linux with evdev (any modern distribution)
- `gcc`, `make`, `jq`
- Root access (for systemd service and uinput)

Install dependencies on Ubuntu/Debian:

```bash
sudo apt install gcc make jq
```

## CLI Commands

| Command | Description |
|---------|-------------|
| `set <from> <to> [--<mod> passthrough]` | Add or update a key mapping |
| `remove <from>` | Remove a key mapping |
| `list` | Show all mappings with key names |
| `restart` | Restart the remapper service |
| `install` | Compile and install everything |
| `uninstall` | Remove everything |

## Configuration

Config file: `~/.config/remap-ctl/config.json`

```json
{
  "device": "auto",
  "mappings": [
    {
      "from": 102,
      "to": 53,
      "modifiers": {
        "ctrl": "passthrough"
      }
    }
  ]
}
```

### Fields

- **device**: `"auto"` to auto-detect keyboard, or a device name substring to match
- **mappings**: Array of mapping objects
  - **from**: Source evdev keycode (integer)
  - **to**: Target evdev keycode (integer)
  - **modifiers**: Object where keys are modifier names (`ctrl`, `shift`, `alt`, `super`) or compounds (`ctrl+shift`), and values are `"passthrough"` to skip remapping when that modifier combo is active

### Common Keycodes

| Code | Key | Code | Key |
|------|-----|------|-----|
| 102 | HOME | 107 | END |
| 104 | PAGEUP | 109 | PAGEDOWN |
| 53 | SLASH | 111 | DELETE |
| 110 | INSERT | 14 | BACKSPACE |

Full list: `/usr/include/linux/input-event-codes.h`

## Architecture

```
Physical Keyboard ──► /dev/input/eventX ──► remap-ctl ──► /dev/uinput ──► Virtual Keyboard
                         (EVIOCGRAB)         (remap)       (uinput)        (to X11/Wayland/TTY)
```

Single-file C daemon (~400 lines) with vendored cJSON for JSON parsing. Runs as a systemd service.

## License

MIT
