/*
 * remap-ctl — evdev key remapper daemon for Linux
 *
 * Grabs a physical keyboard via EVIOCGRAB, reads events, remaps keycodes
 * according to a JSON config, and forwards them through a uinput virtual
 * keyboard. Works across X11, Wayland, and TTY.
 *
 * Usage: remap-ctl [config-path]
 *   default config: ~/.config/remap-ctl/config.json
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <signal.h>
#include <dirent.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <sys/ioctl.h>
#include <sys/stat.h>

#include "cJSON.h"

/* ------------------------------------------------------------------ */
/* Constants                                                          */
/* ------------------------------------------------------------------ */

#define MAX_MAPPINGS    64
#define MAX_MODIFIER_LEN 128
#define MAX_ACTIVE_REMAP 256

/* Modifier bit flags — kept in alphabetical order for key construction */
#define MOD_ALT   (1 << 0)
#define MOD_CTRL  (1 << 1)
#define MOD_SHIFT (1 << 2)
#define MOD_SUPER (1 << 3)

/* ------------------------------------------------------------------ */
/* Data types                                                         */
/* ------------------------------------------------------------------ */

typedef struct {
    int from;
    int to;
    char passthrough_modifiers[MAX_MODIFIER_LEN]; /* sorted modifier combo that should passthrough */
} mapping_t;

typedef struct {
    char device[256];       /* "auto" or device name substring */
    mapping_t mappings[MAX_MAPPINGS];
    int mapping_count;
} config_t;

/* Track which keys were remapped on press so we send correct release */
typedef struct {
    int original_code;
    int remapped_code;
} active_remap_t;

/* ------------------------------------------------------------------ */
/* Globals                                                            */
/* ------------------------------------------------------------------ */

static int fd_grab  = -1;   /* grabbed physical device fd */
static int fd_uinput = -1;  /* uinput virtual device fd   */
static volatile sig_atomic_t running = 1;

/* Current modifier state */
static int mod_state = 0;

/* Active remap tracking */
static active_remap_t active_remaps[MAX_ACTIVE_REMAP];
static int active_remap_count = 0;

/* ------------------------------------------------------------------ */
/* Signal handler — release grab before exit (critical!)              */
/* ------------------------------------------------------------------ */

static void signal_handler(int sig) {
    (void)sig;
    running = 0;
}

static void cleanup(void) {
    if (fd_grab >= 0) {
        ioctl(fd_grab, EVIOCGRAB, 0);
        close(fd_grab);
        fd_grab = -1;
    }
    if (fd_uinput >= 0) {
        ioctl(fd_uinput, UI_DEV_DESTROY);
        close(fd_uinput);
        fd_uinput = -1;
    }
}

/* ------------------------------------------------------------------ */
/* Modifier helpers                                                   */
/* ------------------------------------------------------------------ */

static int is_modifier_key(int code) {
    switch (code) {
    case KEY_LEFTSHIFT:  case KEY_RIGHTSHIFT:  return MOD_SHIFT;
    case KEY_LEFTCTRL:   case KEY_RIGHTCTRL:   return MOD_CTRL;
    case KEY_LEFTALT:    case KEY_RIGHTALT:    return MOD_ALT;
    case KEY_LEFTMETA:   case KEY_RIGHTMETA:   return MOD_SUPER;
    default: return 0;
    }
}

/* Build alphabetically sorted modifier string from bitmask.
 * Example: MOD_ALT | MOD_CTRL → "alt+ctrl" */
static void build_modifier_string(int mods, char *buf, size_t bufsz) {
    buf[0] = '\0';
    /* Alphabetical order: alt, ctrl, shift, super */
    const struct { int flag; const char *name; } order[] = {
        { MOD_ALT,   "alt"   },
        { MOD_CTRL,  "ctrl"  },
        { MOD_SHIFT, "shift" },
        { MOD_SUPER, "super" },
    };
    int first = 1;
    for (int i = 0; i < 4; i++) {
        if (mods & order[i].flag) {
            if (!first) strncat(buf, "+", bufsz - strlen(buf) - 1);
            strncat(buf, order[i].name, bufsz - strlen(buf) - 1);
            first = 0;
        }
    }
}

/* ------------------------------------------------------------------ */
/* Config loading                                                     */
/* ------------------------------------------------------------------ */

static void default_config(config_t *cfg) {
    strcpy(cfg->device, "auto");
    cfg->mapping_count = 0;
}

/* Parse a modifier object from JSON, returning a sorted modifier string
 * for which passthrough applies. E.g. {"ctrl": "passthrough"} → "ctrl"
 * Compound: {"ctrl+shift": "passthrough"} → "ctrl+shift" */
static void parse_modifiers(cJSON *mod_obj, char *passthrough_buf, size_t bufsz) {
    passthrough_buf[0] = '\0';
    if (!mod_obj || !cJSON_IsObject(mod_obj)) return;

    /* Collect all modifier combos that have "passthrough" value */
    cJSON *item = NULL;
    cJSON_ArrayForEach(item, mod_obj) {
        if (cJSON_IsString(item) && strcmp(item->valuestring, "passthrough") == 0) {
            /* The key is the modifier name or compound like "ctrl+shift" */
            if (passthrough_buf[0] != '\0')
                strncat(passthrough_buf, ",", bufsz - strlen(passthrough_buf) - 1);
            strncat(passthrough_buf, item->string, bufsz - strlen(passthrough_buf) - 1);
        }
    }
}

static int load_config(const char *path, config_t *cfg) {
    default_config(cfg);

    FILE *f = fopen(path, "r");
    if (!f) {
        fprintf(stderr, "remap-ctl: config not found at %s, using defaults\n", path);
        return 0;
    }

    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);

    char *buf = malloc(len + 1);
    if (!buf) { fclose(f); return -1; }
    fread(buf, 1, len, f);
    buf[len] = '\0';
    fclose(f);

    cJSON *root = cJSON_Parse(buf);
    free(buf);
    if (!root) {
        fprintf(stderr, "remap-ctl: failed to parse config JSON\n");
        return -1;
    }

    cJSON *dev = cJSON_GetObjectItem(root, "device");
    if (dev && cJSON_IsString(dev))
        strncpy(cfg->device, dev->valuestring, sizeof(cfg->device) - 1);

    cJSON *maps = cJSON_GetObjectItem(root, "mappings");
    if (maps && cJSON_IsArray(maps)) {
        cJSON *m = NULL;
        cJSON_ArrayForEach(m, maps) {
            if (cfg->mapping_count >= MAX_MAPPINGS) break;

            cJSON *from_j = cJSON_GetObjectItem(m, "from");
            cJSON *to_j   = cJSON_GetObjectItem(m, "to");
            if (!from_j || !to_j) continue;

            mapping_t *mp = &cfg->mappings[cfg->mapping_count];
            mp->from = from_j->valueint;
            mp->to   = to_j->valueint;

            cJSON *mods = cJSON_GetObjectItem(m, "modifiers");
            parse_modifiers(mods, mp->passthrough_modifiers, sizeof(mp->passthrough_modifiers));

            cfg->mapping_count++;
        }
    }

    cJSON_Delete(root);
    fprintf(stderr, "remap-ctl: loaded %d mapping(s) from %s\n", cfg->mapping_count, path);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Device auto-detection                                              */
/* ------------------------------------------------------------------ */

/* Check if an event device is a keyboard that has the key we're looking for */
static int device_has_key(int fd, int keycode) {
    unsigned long evbits[(EV_MAX / (sizeof(unsigned long) * 8)) + 1] = {0};
    if (ioctl(fd, EVIOCGBIT(0, sizeof(evbits)), evbits) < 0)
        return 0;

    /* Must support EV_KEY */
    if (!(evbits[EV_KEY / (sizeof(unsigned long) * 8)] &
          (1UL << (EV_KEY % (sizeof(unsigned long) * 8)))))
        return 0;

    unsigned long keybits[(KEY_MAX / (sizeof(unsigned long) * 8)) + 1] = {0};
    if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keybits)), keybits) < 0)
        return 0;

    return !!(keybits[keycode / (sizeof(unsigned long) * 8)] &
              (1UL << (keycode % (sizeof(unsigned long) * 8))));
}

/* Check if device looks like a real keyboard (has letter keys, not just media) */
static int is_keyboard(int fd) {
    unsigned long keybits[(KEY_MAX / (sizeof(unsigned long) * 8)) + 1] = {0};
    if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keybits)), keybits) < 0)
        return 0;

    /* Must have at least KEY_A .. KEY_Z */
    for (int k = KEY_A; k <= KEY_Z; k++) {
        if (!(keybits[k / (sizeof(unsigned long) * 8)] &
              (1UL << (k % (sizeof(unsigned long) * 8)))))
            return 0;
    }
    return 1;
}

static int find_keyboard(const config_t *cfg) {
    char path[64];
    char name[256];

    for (int i = 0; i < 32; i++) {
        snprintf(path, sizeof(path), "/dev/input/event%d", i);
        int fd = open(path, O_RDONLY);
        if (fd < 0) continue;

        if (!is_keyboard(fd)) {
            close(fd);
            continue;
        }

        if (strcmp(cfg->device, "auto") != 0) {
            /* Match by name substring */
            if (ioctl(fd, EVIOCGNAME(sizeof(name)), name) >= 0) {
                if (strstr(name, cfg->device) == NULL) {
                    close(fd);
                    continue;
                }
            }
        }

        /* For auto mode: also verify it has the first mapped key */
        if (cfg->mapping_count > 0 && strcmp(cfg->device, "auto") == 0) {
            if (!device_has_key(fd, cfg->mappings[0].from)) {
                close(fd);
                continue;
            }
        }

        if (ioctl(fd, EVIOCGNAME(sizeof(name)), name) >= 0)
            fprintf(stderr, "remap-ctl: using device %s (%s)\n", path, name);
        else
            fprintf(stderr, "remap-ctl: using device %s\n", path);

        return fd;
    }

    fprintf(stderr, "remap-ctl: no suitable keyboard found\n");
    return -1;
}

/* ------------------------------------------------------------------ */
/* Virtual device (uinput)                                            */
/* ------------------------------------------------------------------ */

static int create_virtual_device(void) {
    int fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK);
    if (fd < 0) {
        perror("remap-ctl: open /dev/uinput");
        return -1;
    }

    /* Enable EV_KEY, EV_SYN, EV_MSC */
    ioctl(fd, UI_SET_EVBIT, EV_KEY);
    ioctl(fd, UI_SET_EVBIT, EV_SYN);
    ioctl(fd, UI_SET_EVBIT, EV_MSC);
    ioctl(fd, UI_SET_MSCBIT, MSC_SCAN);

    /* Enable all key codes */
    for (int i = 0; i < KEY_MAX; i++)
        ioctl(fd, UI_SET_KEYBIT, i);

    struct uinput_setup usetup;
    memset(&usetup, 0, sizeof(usetup));
    usetup.id.bustype = BUS_USB;
    usetup.id.vendor  = 0x1234;
    usetup.id.product = 0x5678;
    snprintf(usetup.name, UINPUT_MAX_NAME_SIZE, "remap-ctl virtual keyboard");

    if (ioctl(fd, UI_DEV_SETUP, &usetup) < 0) {
        perror("remap-ctl: UI_DEV_SETUP");
        close(fd);
        return -1;
    }

    if (ioctl(fd, UI_DEV_CREATE) < 0) {
        perror("remap-ctl: UI_DEV_CREATE");
        close(fd);
        return -1;
    }

    fprintf(stderr, "remap-ctl: virtual keyboard created\n");
    return fd;
}

/* ------------------------------------------------------------------ */
/* Active remap tracking                                              */
/* ------------------------------------------------------------------ */

static void track_remap(int original, int remapped) {
    if (active_remap_count >= MAX_ACTIVE_REMAP) return;
    active_remaps[active_remap_count].original_code = original;
    active_remaps[active_remap_count].remapped_code = remapped;
    active_remap_count++;
}

/* Returns the remapped code if found, otherwise -1. Removes entry on find. */
static int find_and_remove_remap(int original) {
    for (int i = 0; i < active_remap_count; i++) {
        if (active_remaps[i].original_code == original) {
            int code = active_remaps[i].remapped_code;
            active_remaps[i] = active_remaps[active_remap_count - 1];
            active_remap_count--;
            return code;
        }
    }
    return -1;
}

/* ------------------------------------------------------------------ */
/* Passthrough check                                                  */
/* ------------------------------------------------------------------ */

/* Check if the current modifier state matches any passthrough modifier combo
 * for the given mapping. Returns 1 if should passthrough (no remap). */
static int should_passthrough(const mapping_t *mp, int current_mods) {
    if (mp->passthrough_modifiers[0] == '\0') return 0;
    if (current_mods == 0) return 0;

    /* Build current modifier string */
    char current_str[MAX_MODIFIER_LEN];
    build_modifier_string(current_mods, current_str, sizeof(current_str));

    /* passthrough_modifiers may contain comma-separated combos */
    char tmp[MAX_MODIFIER_LEN];
    strncpy(tmp, mp->passthrough_modifiers, sizeof(tmp) - 1);
    tmp[sizeof(tmp) - 1] = '\0';

    char *saveptr = NULL;
    char *token = strtok_r(tmp, ",", &saveptr);
    while (token) {
        if (strcmp(token, current_str) == 0) return 1;
        token = strtok_r(NULL, ",", &saveptr);
    }

    return 0;
}

/* ------------------------------------------------------------------ */
/* Emit event helper                                                  */
/* ------------------------------------------------------------------ */

static void emit(int fd, int type, int code, int val) {
    struct input_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.type  = type;
    ev.code  = code;
    ev.value = val;
    write(fd, &ev, sizeof(ev));
}

/* ------------------------------------------------------------------ */
/* Main                                                               */
/* ------------------------------------------------------------------ */

int main(int argc, char *argv[]) {
    /* Determine config path */
    char config_path[512];
    if (argc > 1) {
        strncpy(config_path, argv[1], sizeof(config_path) - 1);
        config_path[sizeof(config_path) - 1] = '\0';
    } else {
        const char *home = getenv("HOME");
        if (!home) home = "/root";
        snprintf(config_path, sizeof(config_path),
                 "%s/.config/remap-ctl/config.json", home);
    }

    /* Load config */
    config_t cfg;
    if (load_config(config_path, &cfg) < 0) {
        fprintf(stderr, "remap-ctl: fatal config error, exiting\n");
        return 1;
    }

    if (cfg.mapping_count == 0) {
        fprintf(stderr, "remap-ctl: no mappings configured, nothing to do\n");
        return 0;
    }

    /* Set up signal handlers (must be before grab!) */
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = signal_handler;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);

    /* Find and grab the keyboard */
    fd_grab = find_keyboard(&cfg);
    if (fd_grab < 0) {
        fprintf(stderr, "remap-ctl: cannot open keyboard device\n");
        return 1;
    }

    /* Create virtual keyboard */
    fd_uinput = create_virtual_device();
    if (fd_uinput < 0) {
        close(fd_grab);
        return 1;
    }

    /* Small delay to let uinput settle */
    usleep(200000);

    /* Grab the physical keyboard */
    if (ioctl(fd_grab, EVIOCGRAB, 1) < 0) {
        perror("remap-ctl: EVIOCGRAB");
        cleanup();
        return 1;
    }
    fprintf(stderr, "remap-ctl: keyboard grabbed, remapping active\n");

    /* Register cleanup */
    atexit(cleanup);

    /* Event loop */
    struct input_event ev;
    while (running) {
        ssize_t n = read(fd_grab, &ev, sizeof(ev));
        if (n < 0) {
            if (errno == EINTR) continue;
            perror("remap-ctl: read");
            break;
        }
        if (n != sizeof(ev)) continue;

        /* Track modifier state */
        if (ev.type == EV_KEY) {
            int mod_flag = is_modifier_key(ev.code);
            if (mod_flag) {
                if (ev.value == 1)      /* press */
                    mod_state |= mod_flag;
                else if (ev.value == 0) /* release */
                    mod_state &= ~mod_flag;
                /* Forward modifier events as-is */
                emit(fd_uinput, ev.type, ev.code, ev.value);
                emit(fd_uinput, EV_SYN, SYN_REPORT, 0);
                continue;
            }

            /* Key press (value=1): check mappings */
            if (ev.value == 1) {
                int remapped = 0;
                for (int i = 0; i < cfg.mapping_count; i++) {
                    if (cfg.mappings[i].from == ev.code) {
                        if (should_passthrough(&cfg.mappings[i], mod_state)) {
                            /* Passthrough: send original keycode */
                            break;
                        }
                        /* Remap */
                        track_remap(ev.code, cfg.mappings[i].to);
                        emit(fd_uinput, ev.type, cfg.mappings[i].to, ev.value);
                        emit(fd_uinput, EV_SYN, SYN_REPORT, 0);
                        remapped = 1;
                        break;
                    }
                }
                if (!remapped) {
                    emit(fd_uinput, ev.type, ev.code, ev.value);
                    emit(fd_uinput, EV_SYN, SYN_REPORT, 0);
                }
                continue;
            }

            /* Key release (value=0): check active remaps */
            if (ev.value == 0) {
                int code = find_and_remove_remap(ev.code);
                if (code >= 0) {
                    emit(fd_uinput, ev.type, code, ev.value);
                    emit(fd_uinput, EV_SYN, SYN_REPORT, 0);
                } else {
                    emit(fd_uinput, ev.type, ev.code, ev.value);
                    emit(fd_uinput, EV_SYN, SYN_REPORT, 0);
                }
                continue;
            }

            /* Key repeat (value=2): check active remaps */
            if (ev.value == 2) {
                /* Check if this key is currently remapped */
                for (int i = 0; i < active_remap_count; i++) {
                    if (active_remaps[i].original_code == ev.code) {
                        emit(fd_uinput, ev.type, active_remaps[i].remapped_code, ev.value);
                        emit(fd_uinput, EV_SYN, SYN_REPORT, 0);
                        goto next_event;
                    }
                }
                emit(fd_uinput, ev.type, ev.code, ev.value);
                emit(fd_uinput, EV_SYN, SYN_REPORT, 0);
                continue;
            }
        }

        /* Forward all other events (EV_SYN, EV_MSC, etc.) as-is */
        emit(fd_uinput, ev.type, ev.code, ev.value);

next_event:
        ;
    }

    fprintf(stderr, "remap-ctl: shutting down\n");
    cleanup();
    return 0;
}
