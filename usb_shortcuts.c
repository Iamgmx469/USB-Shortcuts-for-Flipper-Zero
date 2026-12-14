/*
 * USB Shortcuts - a USB keyboard / mouse shortcut launcher for Flipper Zero.
 *
 * Built against the Unleashed USB HID HAL API.
 *
 *  LIST mode    Up/Down scroll, OK runs the shortcut, hold OK edits it,
 *               Left = mouse mode, Right = arrow-key mode,
 *               Back (tap) = send the "back" key, hold Back = exit.
 *  ARROW mode   D-pad = arrow keys, OK = Enter, Back (tap) = back key, hold Back = list.
 *  MOUSE mode   D-pad moves the pointer, OK = left click (hold to drag),
 *               Back (tap) = right click, hold Back = list.
 *  KEYBOARD     Live typing: OK sends the key, hold OK sends it with Shift (or taps a
 *               modifier on its own), Back (tap) = backspace, hold Back = list.
 *  EDITOR       On-screen QWERTY. OK adds a key (with any toggled modifiers),
 *               Back = undo, hold Back = save / rename / delete menu.
 *
 * A shortcut step is a key combo, "typed text" or a WAIT:ms pause, so one shortcut can
 * open a program the way a BadUSB script does, over USB.
 *
 * Shortcuts live in /ext/apps_data/usb_shortcuts/shortcuts.txt (plain text, editable).
 */

#include <furi.h>
#include <furi_hal.h>
#include <gui/gui.h>
#include <input/input.h>
#include <storage/storage.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TAG "UsbShortcuts"

#define APP_DIR   EXT_PATH("apps_data/usb_shortcuts")
#define CFG_PATH  APP_DIR "/shortcuts.txt"
#define KEYS_PATH APP_DIR "/.usb_keys"

#define MAX_SHORTCUTS 40
#define MAX_STEPS     12
#define TEXT_POOL     128 /* typed text per shortcut, all its text steps together */
#define LINE_LEN      640 /* longest line written back to shortcuts.txt */
#define NAME_LEN      21
#define MAX_FILE_SIZE (24 * 1024)
#define BAK_PATH      APP_DIR "/shortcuts.bak"

/* Modifier bits. They line up with the HID profile: (mods << 8) | keycode. */
#define MOD_CTRL  0x01
#define MOD_SHIFT 0x02
#define MOD_ALT   0x04
#define MOD_GUI   0x08

/* Keys with this bit set are HID "consumer" (media) usages instead of keyboard usages. */
#define CONSUMER_FLAG 0x8000
#define CODE_MASK     0x7FFF

#define HID_MOUSE_LEFT  0x01
#define HID_MOUSE_RIGHT 0x02

#define KEY_ENTER 0x28
#define KEY_ESC   0x29
#define KEY_BKSP  0x2A
#define KEY_RIGHT 0x4F
#define KEY_LEFT  0x50
#define KEY_DOWN  0x51
#define KEY_UP    0x52

#define KEY_TAP_MS         40
#define TYPE_MS            20 /* press and gap time per typed character */
#define MAX_WAIT_MS        5000
#define STEP_GAP_MS        60
#define MOUSE_PERIOD_MS    30
#define LIST_VISIBLE_ROWS  5
#define LIST_EXTRA_ROWS    3 /* "New shortcut", "USB connection", "Keyboard" */
#define GRID_PAGES         3

/* ------------------------------------------------------------------------- */
/* Data model                                                                */
/* ------------------------------------------------------------------------- */

typedef enum {
    StepKey,
    StepText,
    StepWait,
} StepType;

typedef struct {
    uint8_t type;
    uint8_t mods;
    /* StepKey: 0 = modifier only, CONSUMER_FLAG | code = media key.
     * StepText: offset into the shortcut's text. StepWait: milliseconds. */
    uint16_t key;
} Step;

typedef struct {
    char name[NAME_LEN];
    uint8_t step_count;
    Step steps[MAX_STEPS];
    uint8_t text_used;
    char text[TEXT_POOL]; /* NUL separated strings */
} Shortcut;

typedef struct {
    const char* name;
    uint16_t code;
} KeyDef;

/* Canonical names come first, aliases after (only used when reading the file). */
static const KeyDef named_keys[] = {
    {"ENTER", 0x28},
    {"ESC", 0x29},
    {"BKSP", 0x2A},
    {"TAB", 0x2B},
    {"SPACE", 0x2C},
    {"-", 0x2D},
    {"=", 0x2E},
    {"[", 0x2F},
    {"]", 0x30},
    {"\\", 0x31},
    {";", 0x33},
    {"'", 0x34},
    {"`", 0x35},
    {",", 0x36},
    {".", 0x37},
    {"/", 0x38},
    {"CAPS", 0x39},
    {"PRTSC", 0x46},
    {"SCRLK", 0x47},
    {"PAUSE", 0x48},
    {"INS", 0x49},
    {"HOME", 0x4A},
    {"PGUP", 0x4B},
    {"DEL", 0x4C},
    {"END", 0x4D},
    {"PGDN", 0x4E},
    {"RIGHT", 0x4F},
    {"LEFT", 0x50},
    {"DOWN", 0x51},
    {"UP", 0x52},
    {"MENU", 0x65},
    {"VOLUP", CONSUMER_FLAG | 0xE9},
    {"VOLDN", CONSUMER_FLAG | 0xEA},
    {"MUTE", CONSUMER_FLAG | 0xE2},
    {"PLAY", CONSUMER_FLAG | 0xCD},
    {"NEXT", CONSUMER_FLAG | 0xB5},
    {"PREV", CONSUMER_FLAG | 0xB6},
    {"BRIUP", CONSUMER_FLAG | 0x6F},
    {"BRIDN", CONSUMER_FLAG | 0x70},
    {"ACHOME", CONSUMER_FLAG | 0x223},
    {"ACBACK", CONSUMER_FLAG | 0x224},
    {"GLOBE", CONSUMER_FLAG | 0x29D},
    /* aliases */
    {"RETURN", 0x28},
    {"ESCAPE", 0x29},
    {"BACKSPACE", 0x2A},
    {"SPC", 0x2C},
    {"DELETE", 0x4C},
    {"INSERT", 0x49},
    {"PAGEUP", 0x4B},
    {"PAGEDOWN", 0x4E},
    {"PRINTSCREEN", 0x46},
    {"CAPSLOCK", 0x39},
    {"APPS", 0x65},
};
#define NAMED_KEY_COUNT (sizeof(named_keys) / sizeof(named_keys[0]))

typedef struct {
    const char* name;
    uint8_t bit;
} ModDef;

static const ModDef mod_defs[] = {
    {"CTRL", MOD_CTRL},
    {"CONTROL", MOD_CTRL},
    {"SHIFT", MOD_SHIFT},
    {"ALT", MOD_ALT},
    {"OPT", MOD_ALT},
    {"OPTION", MOD_ALT},
    {"GUI", MOD_GUI},
    {"WIN", MOD_GUI},
    {"CMD", MOD_GUI},
    {"META", MOD_GUI},
    {"SUPER", MOD_GUI},
};
#define MOD_DEF_COUNT (sizeof(mod_defs) / sizeof(mod_defs[0]))

/* ------------------------------------------------------------------------- */
/* Small string helpers (kept dependency-free on purpose)                    */
/* ------------------------------------------------------------------------- */

static char up_char(char c) {
    return (c >= 'a' && c <= 'z') ? (char)(c - 32) : c;
}

static bool str_ieq(const char* a, const char* b) {
    while(*a && *b) {
        if(up_char(*a) != up_char(*b)) return false;
        a++;
        b++;
    }
    return *a == *b;
}

static void str_copy(char* dst, size_t cap, const char* src) {
    if(cap == 0) return;
    size_t i = 0;
    while(src[i] && i < cap - 1) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = 0;
}

static void str_append(char* dst, size_t cap, const char* src) {
    size_t len = strlen(dst);
    if(len >= cap) return;
    str_copy(dst + len, cap - len, src);
}

static char* str_trim(char* s) {
    while(*s == ' ' || *s == '\t') s++;
    size_t len = strlen(s);
    while(len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t' || s[len - 1] == '\r' ||
                      s[len - 1] == '\n')) {
        s[--len] = 0;
    }
    return s;
}

/* ------------------------------------------------------------------------- */
/* Key / step <-> text                                                       */
/* ------------------------------------------------------------------------- */

static uint8_t mod_from_name(const char* name) {
    for(size_t i = 0; i < MOD_DEF_COUNT; i++) {
        if(str_ieq(name, mod_defs[i].name)) return mod_defs[i].bit;
    }
    return 0;
}

static bool key_from_name(const char* name, uint16_t* code) {
    size_t len = strlen(name);
    if(len == 1) {
        char c = up_char(name[0]);
        if(c >= 'A' && c <= 'Z') {
            *code = (uint16_t)(0x04 + (c - 'A'));
            return true;
        }
        if(c >= '1' && c <= '9') {
            *code = (uint16_t)(0x1E + (c - '1'));
            return true;
        }
        if(c == '0') {
            *code = 0x27;
            return true;
        }
    }
    if((name[0] == 'F' || name[0] == 'f') && len >= 2 && len <= 3) {
        int n = 0;
        bool ok = true;
        for(size_t i = 1; i < len; i++) {
            if(name[i] < '0' || name[i] > '9') ok = false;
            n = n * 10 + (name[i] - '0');
        }
        if(ok && n >= 1 && n <= 12) {
            *code = (uint16_t)(0x3A + (n - 1));
            return true;
        }
    }
    for(size_t i = 0; i < NAMED_KEY_COUNT; i++) {
        if(str_ieq(name, named_keys[i].name)) {
            *code = named_keys[i].code;
            return true;
        }
    }
    return false;
}

/* Writes the key name. pretty = "Esc" instead of "ESC" (multi-letter names only). */
static void key_to_name(uint16_t key, bool pretty, char* out, size_t cap) {
    out[0] = 0;
    if(cap < 4) return;
    if(key >= 0x04 && key <= 0x1D) {
        snprintf(out, cap, "%c", 'A' + (key - 0x04));
        return;
    }
    if(key >= 0x1E && key <= 0x26) {
        snprintf(out, cap, "%c", '1' + (key - 0x1E));
        return;
    }
    if(key == 0x27) {
        snprintf(out, cap, "0");
        return;
    }
    if(key >= 0x3A && key <= 0x45) {
        snprintf(out, cap, "F%u", (unsigned)(key - 0x3A + 1));
        return;
    }
    for(size_t i = 0; i < NAMED_KEY_COUNT; i++) {
        if(named_keys[i].code == key) {
            str_copy(out, cap, named_keys[i].name);
            if(pretty && strlen(out) > 1) {
                for(size_t j = 1; out[j]; j++) {
                    if(out[j] >= 'A' && out[j] <= 'Z') out[j] = (char)(out[j] + 32);
                }
            }
            return;
        }
    }
    snprintf(out, cap, "?%02X", (unsigned)(key & 0xFF));
}

static void mods_to_text(uint8_t mods, bool pretty, char* out, size_t cap) {
    out[0] = 0;
    if(mods & MOD_CTRL) str_append(out, cap, pretty ? "Ctrl+" : "CTRL+");
    if(mods & MOD_SHIFT) str_append(out, cap, pretty ? "Shift+" : "SHIFT+");
    if(mods & MOD_ALT) str_append(out, cap, pretty ? "Alt+" : "ALT+");
    if(mods & MOD_GUI) str_append(out, cap, pretty ? "Gui+" : "GUI+");
}

static void step_to_text(const Step* s, bool pretty, char* out, size_t cap) {
    char tmp[16];
    mods_to_text(s->mods, pretty, out, cap);
    if(s->key) {
        key_to_name(s->key, pretty, tmp, sizeof(tmp));
        str_append(out, cap, tmp);
    } else {
        size_t len = strlen(out);
        if(len > 0 && out[len - 1] == '+') out[len - 1] = 0; /* modifier-only: drop trailing '+' */
    }
}

static void shortcut_to_text(const Shortcut* sc, bool pretty, char* out, size_t cap) {
    char tmp[40];
    out[0] = 0;
    for(uint8_t i = 0; i < sc->step_count; i++) {
        const Step* s = &sc->steps[i];
        if(i) str_append(out, cap, " ");
        if(s->type == StepText) {
            str_append(out, cap, "\"");
            for(const char* p = sc->text + s->key; *p; p++) {
                char ch[3] = {0, 0, 0};
                if(*p == '"') {
                    ch[0] = '\\';
                    ch[1] = '"';
                } else {
                    ch[0] = *p;
                }
                str_append(out, cap, ch);
            }
            str_append(out, cap, "\"");
        } else if(s->type == StepWait) {
            snprintf(tmp, sizeof(tmp), "WAIT:%u", (unsigned)s->key);
            str_append(out, cap, tmp);
        } else {
            step_to_text(s, pretty, tmp, sizeof(tmp));
            str_append(out, cap, tmp);
        }
    }
}

/* "CTRL+SHIFT+ESC" -> Step. Modifiers first, key last. */
static bool parse_step(const char* token, Step* out) {
    char buf[48];
    if(strlen(token) >= sizeof(buf)) return false;
    str_copy(buf, sizeof(buf), token);

    uint8_t mods = 0;
    uint16_t key = 0;
    char* piece = buf;
    while(piece) {
        char* plus = strchr(piece, '+');
        if(plus) *plus = 0;
        if(*piece == 0) return false;
        uint8_t m = mod_from_name(piece);
        if(m) {
            mods |= m;
        } else {
            if(plus) return false; /* a key must be the last piece */
            if(!key_from_name(piece, &key)) return false;
        }
        piece = plus ? plus + 1 : NULL;
    }
    if(mods == 0 && key == 0) return false;
    if(key & CONSUMER_FLAG) mods = 0;
    out->type = StepKey;
    out->mods = mods;
    out->key = key;
    return true;
}

/* All the steps of one line. Fails as a whole, so a command is never half run. */
static bool parse_steps(const char* p, Shortcut* sc) {
    while(*p) {
        if(*p == ' ' || *p == '\t') {
            p++;
            continue;
        }
        if(sc->step_count >= MAX_STEPS) return false;
        Step s;
        memset(&s, 0, sizeof(s));

        if(*p == '"') {
            p++;
            s.type = StepText;
            s.key = sc->text_used;
            size_t n = sc->text_used;
            while(*p && *p != '"') {
                if(p[0] == '\\' && p[1] == '"') p++; /* \" is a quote inside the text */
                if(*p < 0x20 || *p > 0x7E) return false; /* plain ASCII only */
                if(n >= TEXT_POOL - 1) return false;
                sc->text[n++] = *p++;
            }
            if(*p != '"' || n == sc->text_used) return false;
            p++;
            sc->text[n++] = 0;
            sc->text_used = (uint8_t)n;
        } else {
            char tok[48];
            size_t n = 0;
            while(*p && *p != ' ' && *p != '\t') {
                if(n >= sizeof(tok) - 1) return false;
                tok[n++] = *p++;
            }
            tok[n] = 0;
            if(n > 5 && up_char(tok[0]) == 'W' && up_char(tok[1]) == 'A' &&
               up_char(tok[2]) == 'I' && up_char(tok[3]) == 'T' && tok[4] == ':') {
                uint32_t ms = 0;
                for(size_t i = 5; i < n; i++) {
                    if(tok[i] < '0' || tok[i] > '9') return false;
                    ms = ms * 10 + (uint32_t)(tok[i] - '0');
                    if(ms > MAX_WAIT_MS) ms = MAX_WAIT_MS;
                }
                s.type = StepWait;
                s.key = (uint16_t)ms;
            } else if(!parse_step(tok, &s)) {
                return false;
            }
        }
        sc->steps[sc->step_count++] = s;
    }
    return sc->step_count > 0;
}

/* ------------------------------------------------------------------------- */
/* App state                                                                 */
/* ------------------------------------------------------------------------- */

typedef enum {
    ModeList,
    ModeArrows,
    ModeMouse,
    ModeType,
    ModeKeys,
    ModeFinish,
    ModeName,
} Mode;

typedef enum {
    FinishSave,
    FinishName,
    FinishDelete,
    FinishDiscard,
} FinishItem;

#define HELD_UP    0x01
#define HELD_DOWN  0x02
#define HELD_LEFT  0x04
#define HELD_RIGHT 0x08
#define HELD_OK    0x10
#define HELD_DIRS  (HELD_UP | HELD_DOWN | HELD_LEFT | HELD_RIGHT)

typedef struct {
    Gui* gui;
    ViewPort* view_port;
    FuriMutex* mutex;
    FuriMessageQueue* queue;
    FuriHalUsbInterface* usb_mode_prev;
    bool usb_configured;

    volatile bool connected;
    bool running;

    Shortcut list[MAX_SHORTCUTS];
    uint8_t count;
    Step back_step;
    uint8_t mouse_speed;
    bool layout_us; /* the computer's keyboard layout, used for typed text */
    uint8_t bad_lines; /* shortcut lines that could not be read */

    Mode mode;
    uint8_t sel;
    uint8_t held;
    uint32_t hold_start;
    uint32_t last_move;
    uint32_t right_flash_until;

    /* editor */
    Shortcut edit;
    int edit_index; /* -1 = new shortcut */
    uint8_t pending_mods;
    uint8_t page;
    uint8_t row;
    uint8_t col;
    uint8_t menu_sel;

    /* live keyboard: the most recent characters sent, shown at the top */
    char typed[32];

    char flash[40];
    uint32_t flash_until;
} App;

static void flash_msg(App* app, const char* msg, uint32_t ms) {
    str_copy(app->flash, sizeof(app->flash), msg);
    app->flash_until = furi_get_tick() + ms;
    if(app->flash_until == 0) app->flash_until = 1;
}

/* ------------------------------------------------------------------------- */
/* Config file                                                               */
/* ------------------------------------------------------------------------- */

#define CFG_HEADER                                                                  \
    "# BT Shortcuts - one shortcut per line:   Name|STEP STEP ...\n"                \
    "# A STEP is MODS+KEY (e.g. CTRL+SHIFT+ESC), \"text to type\" or WAIT:500\n"    \
    "# (milliseconds). Steps are space separated and run one after another.\n"      \
    "# MODS : CTRL SHIFT ALT GUI   (GUI = Windows key / Cmd)\n"                    \
    "# KEYS : A-Z 0-9 F1-F12 ENTER ESC TAB SPACE BKSP DEL INS HOME END PGUP PGDN\n" \
    "#        UP DOWN LEFT RIGHT PRTSC CAPS MENU - = [ ] \\ ; ' ` , . /\n"           \
    "# MEDIA: VOLUP VOLDN MUTE PLAY NEXT PREV BRIUP BRIDN ACHOME ACBACK GLOBE\n"     \
    "# A lone modifier (e.g. GUI) just taps that key.\n"                            \
    "# @back = what the Back button sends (default ESC; try ACBACK on Android)\n"   \
    "# @mouse_speed = 1 (slow) .. 10 (fast)\n"                                      \
    "# @layout = the computer's keyboard layout, UK or US (for typed text)\n"       \
    "# The app rewrites this file when you save from the editor (comments are\n"    \
    "# replaced by this header).\n"

static const char default_cfg[] = CFG_HEADER
    "@back=ESC\n"
    "@mouse_speed=5\n"
    "@layout=UK\n"
    "\n"
    "YT Play/Pause|K\n"
    "YT Forward 10s|L\n"
    "YT Back 10s|J\n"
    "YT Next Video|SHIFT+N\n"
    "YT Fullscreen|F\n"
    "Open Chrome|GUI+R WAIT:600 \"chrome\" ENTER\n"
    "Open YouTube|GUI+R WAIT:600 \"https://youtube.com\" ENTER\n"
    "Open Spotify|GUI+R WAIT:600 \"spotify:\" ENTER\n"
    "Open Notepad|GUI+R WAIT:600 \"notepad\" ENTER\n"
    "Open Calculator|GUI+R WAIT:600 \"calc\" ENTER\n"
    "Task Manager|CTRL+SHIFT+ESC\n"
    "Alt+Tab|ALT+TAB\n"
    "Cmd+Tab (Mac/iPad)|GUI+TAB\n"
    "Show Desktop|GUI+D\n"
    "Lock PC|GUI+L\n"
    "Copy|CTRL+C\n"
    "Paste|CTRL+V\n"
    "Cut|CTRL+X\n"
    "Undo|CTRL+Z\n"
    "Select All|CTRL+A\n"
    "Close Window|ALT+F4\n"
    "Screenshot Win|GUI+SHIFT+S\n"
    "Screenshot Mac|GUI+SHIFT+4\n"
    "Spotlight / Search|GUI+SPACE\n"
    "iPad Home|GUI+H\n"
    "Play / Pause|PLAY\n"
    "Next Track|NEXT\n"
    "Prev Track|PREV\n"
    "Volume Up|VOLUP\n"
    "Volume Down|VOLDN\n"
    "Mute|MUTE\n";

static void parse_config(App* app, char* text) {
    app->count = 0;
    app->bad_lines = 0;
    char* line = text;
    while(line && *line) {
        char* nl = strchr(line, '\n');
        if(nl) *nl = 0;
        char* l = str_trim(line);

        if(*l == '#' || *l == 0) {
            /* comment / blank */
        } else if(*l == '@') {
            char* eq = strchr(l, '=');
            if(eq) {
                *eq = 0;
                char* key = str_trim(l + 1);
                char* val = str_trim(eq + 1);
                if(str_ieq(key, "back")) {
                    Step s;
                    if(parse_step(val, &s)) app->back_step = s;
                } else if(str_ieq(key, "layout")) {
                    app->layout_us = str_ieq(val, "US");
                } else if(str_ieq(key, "mouse_speed")) {
                    int n = 0;
                    for(const char* p = val; *p >= '0' && *p <= '9'; p++) n = n * 10 + (*p - '0');
                    if(n < 1) n = 1;
                    if(n > 10) n = 10;
                    app->mouse_speed = (uint8_t)n;
                }
            }
        } else if(app->count < MAX_SHORTCUTS) {
            char* bar = strchr(l, '|');
            if(bar) {
                *bar = 0;
                char* name = str_trim(l);
                char* steps = str_trim(bar + 1);
                Shortcut sc;
                memset(&sc, 0, sizeof(sc));
                str_copy(sc.name, sizeof(sc.name), name);

                if(sc.name[0] && parse_steps(steps, &sc)) {
                    app->list[app->count++] = sc;
                } else {
                    app->bad_lines++;
                }
            } else {
                app->bad_lines++;
            }
        }
        line = nl ? nl + 1 : NULL;
    }
}

static bool save_config(App* app) {
    Storage* storage = furi_record_open(RECORD_STORAGE);
    File* file = storage_file_alloc(storage);
    bool ok = false;

    /* Saving drops lines that could not be read, so keep a copy of the original. */
    if(app->bad_lines) {
        storage_common_remove(storage, BAK_PATH);
        storage_common_copy(storage, CFG_PATH, BAK_PATH);
        app->bad_lines = 0;
    }

    if(storage_file_open(file, CFG_PATH, FSAM_WRITE, FSOM_CREATE_ALWAYS)) {
        char* line = malloc(LINE_LEN);
        char back[40];

        storage_file_write(file, CFG_HEADER, (uint16_t)strlen(CFG_HEADER));
        step_to_text(&app->back_step, false, back, sizeof(back));
        snprintf(
            line,
            LINE_LEN,
            "@back=%s\n@mouse_speed=%u\n@layout=%s\n\n",
            back,
            app->mouse_speed,
            app->layout_us ? "US" : "UK");
        storage_file_write(file, line, (uint16_t)strlen(line));

        for(uint8_t i = 0; i < app->count; i++) {
            snprintf(line, LINE_LEN, "%s|", app->list[i].name);
            size_t used = strlen(line);
            shortcut_to_text(&app->list[i], false, line + used, LINE_LEN - used - 1);
            str_append(line, LINE_LEN, "\n");
            storage_file_write(file, line, (uint16_t)strlen(line));
        }
        free(line);
        ok = true;
    }
    storage_file_close(file);
    storage_file_free(file);
    furi_record_close(RECORD_STORAGE);
    return ok;
}

static void load_config(App* app) {
    app->back_step.mods = 0;
    app->back_step.key = KEY_ESC;
    app->mouse_speed = 5;
    app->layout_us = false;
    app->count = 0;

    Storage* storage = furi_record_open(RECORD_STORAGE);
    storage_simply_mkdir(storage, EXT_PATH("apps_data"));
    storage_simply_mkdir(storage, APP_DIR);

    File* file = storage_file_alloc(storage);
    bool loaded = false;

    if(storage_file_open(file, CFG_PATH, FSAM_READ, FSOM_OPEN_EXISTING)) {
        uint64_t size = storage_file_size(file);
        if(size > MAX_FILE_SIZE) size = MAX_FILE_SIZE;
        char* buf = malloc((size_t)size + 1);
        size_t got = storage_file_read(file, buf, (size_t)size);
        buf[got] = 0;
        parse_config(app, buf);
        free(buf);
        loaded = true;
    }
    storage_file_close(file);

    if(!loaded) {
        /* First run: write the starter file, then parse the same text. */
        if(storage_file_open(file, CFG_PATH, FSAM_WRITE, FSOM_CREATE_ALWAYS)) {
            storage_file_write(file, default_cfg, (uint16_t)strlen(default_cfg));
            storage_file_close(file);
        }
        size_t len = strlen(default_cfg);
        char* buf = malloc(len + 1);
        memcpy(buf, default_cfg, len + 1);
        parse_config(app, buf);
        free(buf);
    }

    storage_file_free(file);
    furi_record_close(RECORD_STORAGE);
}

/* ------------------------------------------------------------------------- */
/* HID output                                                                */
/* ------------------------------------------------------------------------- */

static void hid_release_all(App* app) {
    if(!app->usb_configured) return;
    furi_hal_hid_kb_release_all();
    furi_hal_hid_consumer_key_release_all();
    furi_hal_hid_mouse_release(HID_MOUSE_BTN_LEFT);
    furi_hal_hid_mouse_release(HID_MOUSE_BTN_RIGHT);
}

static void send_step(App* app, const Step* s) {
    if(!app->usb_configured || !app->connected) return;
    if(s->key & CONSUMER_FLAG) {
        uint16_t code = s->key & CODE_MASK;
        furi_hal_hid_consumer_key_press(code);
        furi_delay_ms(KEY_TAP_MS);
        furi_hal_hid_consumer_key_release(code);
    } else {
        uint16_t value = (uint16_t)((s->mods << 8) | (s->key & 0xFF));
        furi_hal_hid_kb_press(value);
        furi_delay_ms(KEY_TAP_MS);
        furi_hal_hid_kb_release_all();
    }
}

static void send_back(App* app) {
    send_step(app, &app->back_step);
}

/* HID usage (with modifiers) that produces a printable ASCII character. */
static uint16_t char_to_hid(char c, bool layout_us) {
    const uint16_t shift = MOD_SHIFT << 8;
    if(c >= 'a' && c <= 'z') return (uint16_t)(0x04 + (c - 'a'));
    if(c >= 'A' && c <= 'Z') return (uint16_t)(shift | (0x04 + (c - 'A')));
    if(c >= '1' && c <= '9') return (uint16_t)(0x1E + (c - '1'));
    if(c == '0') return 0x27;
    if(c == ' ') return 0x2C;

    if(!layout_us) { /* the keys that differ on a UK keyboard */
        switch(c) {
        case '"':
            return shift | 0x1F;
        case '@':
            return shift | 0x34;
        case '#':
            return 0x32;
        case '~':
            return shift | 0x32;
        case '\\':
            return 0x64;
        case '|':
            return shift | 0x64;
        }
    }

    static const char plain[] = "-=[]\\;'`,./";
    static const char shifted[] = "_+{}|:\"~<>?";
    static const uint8_t codes[] = {
        0x2D, 0x2E, 0x2F, 0x30, 0x31, 0x33, 0x34, 0x35, 0x36, 0x37, 0x38};
    static const char digit_symbols[] = "!@#$%^&*()";

    const char* p = strchr(plain, c);
    if(p) return codes[p - plain];
    p = strchr(shifted, c);
    if(p) return (uint16_t)(shift | codes[p - shifted]);
    p = strchr(digit_symbols, c);
    if(p) return (uint16_t)(shift | (0x1E + (p - digit_symbols)));
    return 0;
}

static void type_text(App* app, const char* text) {
    if(!app->usb_configured || !app->connected) return;
    for(; *text && app->connected; text++) {
        uint16_t value = char_to_hid(*text, app->layout_us);
        if(!value) continue;
        furi_hal_hid_kb_press(value);
        furi_delay_ms(TYPE_MS);
        furi_hal_hid_kb_release_all();
        furi_delay_ms(TYPE_MS);
    }
}

/* Called with the mutex held. It is released while running so the screen can redraw. */
static void run_shortcut(App* app, const Shortcut* sc) {
    if(!app->connected) {
        flash_msg(app, "Not connected yet", 1500);
        return;
    }
    furi_mutex_release(app->mutex);
    for(uint8_t i = 0; i < sc->step_count && app->connected; i++) {
        const Step* s = &sc->steps[i];
        if(s->type == StepText) {
            type_text(app, sc->text + s->key);
        } else if(s->type == StepWait) {
            furi_delay_ms(s->key);
        } else {
            send_step(app, s);
        }
        if(i + 1 < sc->step_count) furi_delay_ms(STEP_GAP_MS);
    }
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    if(app->connected) {
        char msg[40];
        snprintf(msg, sizeof(msg), "> %s", sc->name);
        flash_msg(app, msg, 600);
    } else {
        flash_msg(app, "Connection lost", 1500);
    }
}

static void show_usb_status(App* app) {
    flash_msg(app, app->connected ? "USB host connected" : "Connect USB host", 1500);
}

static void enter_mode(App* app, Mode mode) {
    hid_release_all(app);
    app->held = 0;
    app->mode = mode;
}

/* ------------------------------------------------------------------------- */
/* On-screen keyboard layout                                                 */
/* ------------------------------------------------------------------------- */

typedef enum {
    CellKey,
    CellMod,
    CellPage,
} CellKind;

typedef struct {
    const char* label;
    uint16_t code;
    uint8_t kind;
} Cell;

typedef struct {
    const Cell* cells;
    uint8_t count;
} Row;

typedef struct {
    const Row* rows;
    uint8_t count;
} Page;

#define KEYC(l, c) {l, c, CellKey}
#define MODC(l, b) {l, b, CellMod}
#define PAGEC(l)   {l, 0, CellPage}
#define ROW(arr)   {arr, (uint8_t)(sizeof(arr) / sizeof(arr[0]))}

static const Cell r_mods[] = {
    MODC("Ctrl", MOD_CTRL),
    MODC("Shift", MOD_SHIFT),
    MODC("Alt", MOD_ALT),
    MODC("Gui", MOD_GUI),
};
static const Cell r_num[] = {
    KEYC("1", 0x1E),
    KEYC("2", 0x1F),
    KEYC("3", 0x20),
    KEYC("4", 0x21),
    KEYC("5", 0x22),
    KEYC("6", 0x23),
    KEYC("7", 0x24),
    KEYC("8", 0x25),
    KEYC("9", 0x26),
    KEYC("0", 0x27),
    KEYC("-", 0x2D),
    KEYC("=", 0x2E),
};
static const Cell r_q[] = {
    KEYC("Q", 0x14),
    KEYC("W", 0x1A),
    KEYC("E", 0x08),
    KEYC("R", 0x15),
    KEYC("T", 0x17),
    KEYC("Y", 0x1C),
    KEYC("U", 0x18),
    KEYC("I", 0x0C),
    KEYC("O", 0x12),
    KEYC("P", 0x13),
    KEYC("[", 0x2F),
    KEYC("]", 0x30),
};
static const Cell r_a[] = {
    KEYC("A", 0x04),
    KEYC("S", 0x16),
    KEYC("D", 0x07),
    KEYC("F", 0x09),
    KEYC("G", 0x0A),
    KEYC("H", 0x0B),
    KEYC("J", 0x0D),
    KEYC("K", 0x0E),
    KEYC("L", 0x0F),
    KEYC(";", 0x33),
    KEYC("'", 0x34),
    KEYC("\\", 0x31),
};
static const Cell r_z[] = {
    KEYC("Z", 0x1D),
    KEYC("X", 0x1B),
    KEYC("C", 0x06),
    KEYC("V", 0x19),
    KEYC("B", 0x05),
    KEYC("N", 0x11),
    KEYC("M", 0x10),
    KEYC(",", 0x36),
    KEYC(".", 0x37),
    KEYC("/", 0x38),
    KEYC("`", 0x35),
};
static const Cell r_esc[] = {
    KEYC("Esc", 0x29),
    KEYC("Tab", 0x2B),
    KEYC("Spc", 0x2C),
    KEYC("Ent", 0x28),
    KEYC("Bks", 0x2A),
    PAGEC(">>"),
};
static const Row page0_rows[] = {
    ROW(r_mods),
    ROW(r_num),
    ROW(r_q),
    ROW(r_a),
    ROW(r_z),
    ROW(r_esc),
};

static const Cell r_f1[] = {
    KEYC("F1", 0x3A),
    KEYC("F2", 0x3B),
    KEYC("F3", 0x3C),
    KEYC("F4", 0x3D),
    KEYC("F5", 0x3E),
    KEYC("F6", 0x3F),
};
static const Cell r_f7[] = {
    KEYC("F7", 0x40),
    KEYC("F8", 0x41),
    KEYC("F9", 0x42),
    KEYC("F10", 0x43),
    KEYC("F11", 0x44),
    KEYC("F12", 0x45),
};
static const Cell r_arrows[] = {
    KEYC("Up", 0x52),
    KEYC("Dn", 0x51),
    KEYC("Lt", 0x50),
    KEYC("Rt", 0x4F),
    KEYC("Hom", 0x4A),
    KEYC("End", 0x4D),
};
static const Cell r_nav[] = {
    KEYC("PgU", 0x4B),
    KEYC("PgD", 0x4E),
    KEYC("Ins", 0x49),
    KEYC("Del", 0x4C),
    KEYC("Prt", 0x46),
    KEYC("Cap", 0x39),
};
static const Cell r_misc[] = {
    KEYC("Mnu", 0x65),
    PAGEC(">>"),
};
static const Row page1_rows[] = {
    ROW(r_mods),
    ROW(r_f1),
    ROW(r_f7),
    ROW(r_arrows),
    ROW(r_nav),
    ROW(r_misc),
};

static const Cell r_media1[] = {
    KEYC("Vol+", CONSUMER_FLAG | 0xE9),
    KEYC("Vol-", CONSUMER_FLAG | 0xEA),
    KEYC("Mute", CONSUMER_FLAG | 0xE2),
};
static const Cell r_media2[] = {
    KEYC("Play", CONSUMER_FLAG | 0xCD),
    KEYC("Next", CONSUMER_FLAG | 0xB5),
    KEYC("Prev", CONSUMER_FLAG | 0xB6),
};
static const Cell r_media3[] = {
    KEYC("Bri+", CONSUMER_FLAG | 0x6F),
    KEYC("Bri-", CONSUMER_FLAG | 0x70),
    KEYC("ACHm", CONSUMER_FLAG | 0x223),
    KEYC("ACBk", CONSUMER_FLAG | 0x224),
};
static const Cell r_media4[] = {
    KEYC("Globe", CONSUMER_FLAG | 0x29D),
};
static const Cell r_pageonly[] = {
    PAGEC(">>"),
};
static const Row page2_rows[] = {
    ROW(r_mods),
    ROW(r_media1),
    ROW(r_media2),
    ROW(r_media3),
    ROW(r_media4),
    ROW(r_pageonly),
};

static const Page pages[GRID_PAGES] = {
    {page0_rows, (uint8_t)(sizeof(page0_rows) / sizeof(page0_rows[0]))},
    {page1_rows, (uint8_t)(sizeof(page1_rows) / sizeof(page1_rows[0]))},
    {page2_rows, (uint8_t)(sizeof(page2_rows) / sizeof(page2_rows[0]))},
};

#define GRID_Y0     10
#define GRID_ROW_H  9

static int cell_width(const Cell* c) {
    int w = (int)strlen(c->label) * 6 + 3;
    return w < 10 ? 10 : w;
}

static int cell_x(const Row* row, int col) {
    int x = 0;
    for(int i = 0; i < col; i++) x += cell_width(&row->cells[i]);
    return x;
}

static const Row* cur_row(const App* app) {
    return &pages[app->page].rows[app->row];
}

static int cursor_center(const App* app) {
    const Row* row = cur_row(app);
    return cell_x(row, app->col) + cell_width(&row->cells[app->col]) / 2;
}

/* Put the cursor on the cell of the current row closest to a horizontal position. */
static void grid_snap_col(App* app, int center) {
    const Row* row = cur_row(app);
    int best = 0;
    int best_dist = 100000;
    for(int i = 0; i < row->count; i++) {
        int c = cell_x(row, i) + cell_width(&row->cells[i]) / 2;
        int d = c > center ? c - center : center - c;
        if(d < best_dist) {
            best_dist = d;
            best = i;
        }
    }
    app->col = (uint8_t)best;
}

/* Move to another row, keeping the cursor as close as possible to where it was. */
static void grid_goto_row(App* app, uint8_t new_row) {
    int center = cursor_center(app);
    app->row = new_row;
    grid_snap_col(app, center);
}

/* ------------------------------------------------------------------------- */
/* Live keyboard                                                             */
/* ------------------------------------------------------------------------- */

/* The character a US-layout host gets for a one-character key label. */
static char key_char(char c, bool shift) {
    if(c >= 'A' && c <= 'Z') return shift ? c : (char)(c + 32);
    if(!shift) return c;
    const char* plain = "1234567890-=[];'\\,./`";
    const char* shifted = "!@#$%^&*()_+{}:\"|<>?~";
    const char* p = strchr(plain, c);
    return p ? shifted[p - plain] : c;
}

static void typed_erase(App* app) {
    size_t len = strlen(app->typed);
    if(len) app->typed[len - 1] = 0;
}

static void typed_add(App* app, char ch) {
    size_t len = strlen(app->typed);
    if(len >= sizeof(app->typed) - 1) {
        memmove(app->typed, app->typed + 1, len); /* drop the oldest, keep the terminator */
        len--;
    }
    app->typed[len] = ch;
    app->typed[len + 1] = 0;
}

static void keyboard_open(App* app) {
    app->typed[0] = 0;
    app->pending_mods = 0;
    app->page = 0;
    app->row = 3;
    app->col = 0;
    enter_mode(app, ModeType);
}

static void keyboard_send(App* app, const Cell* cell, uint8_t extra_mods) {
    if(!app->connected) {
        flash_msg(app, "Not connected yet", 1500);
        return;
    }
    Step s;
    s.type = StepKey;
    s.key = cell->code;
    s.mods = (cell->code & CONSUMER_FLAG) ? 0 : (uint8_t)(app->pending_mods | extra_mods);
    send_step(app, &s);
    app->pending_mods = 0;

    /* Ctrl / Alt / Gui combos are commands, not text. */
    if(s.mods & (MOD_CTRL | MOD_ALT | MOD_GUI)) return;
    if(s.key == KEY_BKSP) {
        typed_erase(app);
    } else if(s.key == KEY_ENTER) {
        app->typed[0] = 0;
    } else if(s.key == 0x2C) { /* space */
        typed_add(app, ' ');
    } else if(!(s.key & CONSUMER_FLAG) && cell->label[1] == 0) {
        typed_add(app, key_char(cell->label[0], s.mods & MOD_SHIFT));
    }
}

/* ------------------------------------------------------------------------- */
/* Editor logic                                                              */
/* ------------------------------------------------------------------------- */

static void editor_open(App* app, int index) {
    app->edit_index = index;
    if(index >= 0) {
        app->edit = app->list[index];
    } else {
        memset(&app->edit, 0, sizeof(app->edit));
    }
    app->pending_mods = 0;
    app->page = 0;
    app->row = 3;
    app->col = 0;
    enter_mode(app, ModeKeys);
}

static void editor_add_step(App* app, uint16_t key) {
    if(app->edit.step_count >= MAX_STEPS) {
        flash_msg(app, "Max steps reached", 1000);
        return;
    }
    Step* s = &app->edit.steps[app->edit.step_count++];
    s->type = StepKey;
    s->key = key;
    s->mods = (key & CONSUMER_FLAG) ? 0 : app->pending_mods;
    app->pending_mods = 0;
}

static void editor_name_char(App* app, const Cell* cell) {
    size_t len = strlen(app->edit.name);

    if(cell->label[0] == 'B' && cell->label[1] == 'k') { /* Bks */
        if(len > 0) app->edit.name[len - 1] = 0;
        return;
    }
    if(cell->label[0] == 'E' && cell->label[1] == 'n') { /* Ent = done */
        app->mode = ModeFinish;
        app->menu_sel = 0;
        return;
    }

    char ch = 0;
    if(cell->label[0] == 'S' && cell->label[1] == 'p') { /* Spc */
        ch = ' ';
    } else if(strlen(cell->label) == 1) {
        ch = cell->label[0];
        bool shift = app->pending_mods & MOD_SHIFT;
        bool auto_cap = (len == 0) || (app->edit.name[len - 1] == ' ');
        if(ch >= 'A' && ch <= 'Z') {
            if(!(shift || auto_cap)) ch = (char)(ch + 32);
        } else if(ch >= '0' && ch <= '9' && shift) {
            ch = ")!@#$%^&*("[ch - '0'];
        }
    }
    if(ch && len < NAME_LEN - 1) {
        app->edit.name[len] = ch;
        app->edit.name[len + 1] = 0;
    }
    app->pending_mods = 0;
}

static void editor_press_cell(App* app) {
    const Cell* cell = &cur_row(app)->cells[app->col];
    switch(cell->kind) {
    case CellMod:
        app->pending_mods ^= (uint8_t)cell->code;
        break;
    case CellPage: {
        int center = cursor_center(app); /* measured on the old page, before switching */
        app->page = (uint8_t)((app->page + 1) % GRID_PAGES);
        if(app->row >= pages[app->page].count) app->row = 0;
        grid_snap_col(app, center);
        break;
    }
    default:
        if(app->mode == ModeName) {
            editor_name_char(app, cell);
        } else {
            editor_add_step(app, cell->code);
        }
        break;
    }
}

static void editor_preview(const App* app, char* out, size_t cap) {
    char tmp[24];
    shortcut_to_text(&app->edit, true, out, cap);
    if(app->pending_mods) {
        if(out[0]) str_append(out, cap, " ");
        mods_to_text(app->pending_mods, true, tmp, sizeof(tmp));
        str_append(out, cap, tmp);
    }
}

static uint8_t finish_items(const App* app, FinishItem* items) {
    uint8_t n = 0;
    items[n++] = FinishSave;
    items[n++] = FinishName;
    if(app->edit_index >= 0) items[n++] = FinishDelete;
    items[n++] = FinishDiscard;
    return n;
}

static bool editor_save(App* app) {
    if(app->pending_mods && app->edit.step_count < MAX_STEPS) {
        /* leftover modifiers with no key -> a modifier-only tap (e.g. the Windows key) */
        Step* s = &app->edit.steps[app->edit.step_count++];
        s->type = StepKey;
        s->mods = app->pending_mods;
        s->key = 0;
        app->pending_mods = 0;
    }
    if(app->edit.step_count == 0) {
        flash_msg(app, "Add a key first", 1200);
        return false;
    }
    if(app->edit.name[0] == 0) {
        char tmp[48];
        shortcut_to_text(&app->edit, true, tmp, sizeof(tmp));
        str_copy(app->edit.name, sizeof(app->edit.name), tmp);
    }
    if(app->edit_index >= 0) {
        app->list[app->edit_index] = app->edit;
    } else {
        if(app->count >= MAX_SHORTCUTS) {
            flash_msg(app, "Shortcut list is full", 1500);
            return false;
        }
        app->list[app->count] = app->edit;
        app->edit_index = app->count;
        app->count++;
    }
    app->sel = (uint8_t)app->edit_index;
    if(!save_config(app)) {
        flash_msg(app, "Saved (SD write failed)", 1500);
    } else {
        flash_msg(app, "Saved", 800);
    }
    return true;
}

static void editor_delete(App* app) {
    if(app->edit_index < 0 || app->edit_index >= app->count) return;
    for(int i = app->edit_index; i + 1 < app->count; i++) app->list[i] = app->list[i + 1];
    app->count--;
    if(app->sel >= app->count) app->sel = app->count ? (uint8_t)(app->count - 1) : 0;
    save_config(app);
    flash_msg(app, "Deleted", 800);
}

/* ------------------------------------------------------------------------- */
/* Input handling                                                            */
/* ------------------------------------------------------------------------- */

static bool is_nav_event(const InputEvent* e) {
    return e->type == InputTypeShort || e->type == InputTypeRepeat;
}

static uint8_t held_bit(InputKey key) {
    switch(key) {
    case InputKeyUp:
        return HELD_UP;
    case InputKeyDown:
        return HELD_DOWN;
    case InputKeyLeft:
        return HELD_LEFT;
    case InputKeyRight:
        return HELD_RIGHT;
    case InputKeyOk:
        return HELD_OK;
    default:
        return 0;
    }
}

static uint16_t arrow_code(InputKey key) {
    switch(key) {
    case InputKeyUp:
        return KEY_UP;
    case InputKeyDown:
        return KEY_DOWN;
    case InputKeyLeft:
        return KEY_LEFT;
    case InputKeyRight:
        return KEY_RIGHT;
    default:
        return KEY_ENTER;
    }
}

static void list_input(App* app, const InputEvent* e) {
    uint8_t total = (uint8_t)(app->count + LIST_EXTRA_ROWS);

    if(e->key == InputKeyUp && is_nav_event(e)) {
        app->sel = app->sel ? (uint8_t)(app->sel - 1) : (uint8_t)(total - 1);
    } else if(e->key == InputKeyDown && is_nav_event(e)) {
        app->sel = (uint8_t)((app->sel + 1) % total);
    } else if(e->key == InputKeyOk && e->type == InputTypeShort) {
        if(app->sel < app->count) {
            run_shortcut(app, &app->list[app->sel]);
        } else if(app->sel == app->count) {
            editor_open(app, -1);
        } else if(app->sel == app->count + 1) {
            show_usb_status(app);
        } else {
            keyboard_open(app);
        }
    } else if(e->key == InputKeyOk && e->type == InputTypeLong) {
        if(app->sel < app->count) editor_open(app, app->sel);
    } else if(e->key == InputKeyRight && e->type == InputTypeShort) {
        enter_mode(app, ModeArrows);
    } else if(e->key == InputKeyLeft && e->type == InputTypeShort) {
        enter_mode(app, ModeMouse);
    } else if(e->key == InputKeyBack && e->type == InputTypeShort) {
        send_back(app);
    } else if(e->key == InputKeyBack && e->type == InputTypeLong) {
        app->running = false;
    }
}

static void arrows_input(App* app, const InputEvent* e) {
    if(e->key == InputKeyBack) {
        if(e->type == InputTypeShort) {
            send_back(app);
        } else if(e->type == InputTypeLong) {
            enter_mode(app, ModeList);
        }
        return;
    }
    uint8_t bit = held_bit(e->key);
    if(!bit) return;
    uint16_t code = arrow_code(e->key);
    if(e->type == InputTypePress) {
        app->held |= bit;
        furi_hal_hid_kb_press(code);
    } else if(e->type == InputTypeRelease) {
        if(app->held & bit) {
            app->held = (uint8_t)(app->held & ~bit);
            furi_hal_hid_kb_release(code);
        }
    }
}

static void mouse_input(App* app, const InputEvent* e) {
    if(e->key == InputKeyBack) {
        if(e->type == InputTypeShort) {
            furi_hal_hid_mouse_press(HID_MOUSE_BTN_RIGHT);
            furi_delay_ms(KEY_TAP_MS);
            furi_hal_hid_mouse_release(HID_MOUSE_BTN_RIGHT);
            app->right_flash_until = furi_get_tick() + 150;
        } else if(e->type == InputTypeLong) {
            enter_mode(app, ModeList);
        }
        return;
    }
    uint8_t bit = held_bit(e->key);
    if(!bit) return;

    if(e->type == InputTypePress) {
        if((bit & HELD_DIRS) && !(app->held & HELD_DIRS)) {
            app->hold_start = furi_get_tick();
            app->last_move = 0;
        }
        app->held |= bit;
        if(bit == HELD_OK) furi_hal_hid_mouse_press(HID_MOUSE_BTN_LEFT);
    } else if(e->type == InputTypeRelease) {
        if(app->held & bit) {
            app->held = (uint8_t)(app->held & ~bit);
            if(bit == HELD_OK) furi_hal_hid_mouse_release(HID_MOUSE_BTN_LEFT);
        }
    }
}

static void mouse_tick(App* app) {
    if(app->mode != ModeMouse) return;
    uint8_t dirs = app->held & HELD_DIRS;
    if(!dirs) return;

    uint32_t now = furi_get_tick();
    if(app->last_move && (now - app->last_move) < MOUSE_PERIOD_MS) return;
    app->last_move = now ? now : 1;

    int step = 2 + (int)((now - app->hold_start) / 60); /* speeds up the longer you hold */
    int cap = 4 + app->mouse_speed * 3;
    if(step > cap) step = cap;

    int dx = 0;
    int dy = 0;
    if(dirs & HELD_LEFT) dx -= step;
    if(dirs & HELD_RIGHT) dx += step;
    if(dirs & HELD_UP) dy -= step;
    if(dirs & HELD_DOWN) dy += step;
    if(dx || dy) furi_hal_hid_mouse_move((int8_t)dx, (int8_t)dy);
}

static void keys_input(App* app, const InputEvent* e) {
    const Row* row = cur_row(app);

    if(e->key == InputKeyLeft && is_nav_event(e)) {
        app->col = app->col ? (uint8_t)(app->col - 1) : (uint8_t)(row->count - 1);
    } else if(e->key == InputKeyRight && is_nav_event(e)) {
        app->col = (uint8_t)((app->col + 1) % row->count);
    } else if(e->key == InputKeyUp && is_nav_event(e)) {
        uint8_t n = pages[app->page].count;
        grid_goto_row(app, app->row ? (uint8_t)(app->row - 1) : (uint8_t)(n - 1));
    } else if(e->key == InputKeyDown && is_nav_event(e)) {
        uint8_t n = pages[app->page].count;
        grid_goto_row(app, (uint8_t)((app->row + 1) % n));
    } else if(e->key == InputKeyOk && e->type == InputTypeShort) {
        editor_press_cell(app);
    } else if(e->key == InputKeyBack && e->type == InputTypeShort) {
        if(app->mode == ModeName) {
            size_t len = strlen(app->edit.name);
            if(len) app->edit.name[len - 1] = 0;
        } else if(app->pending_mods) {
            app->pending_mods = 0;
        } else if(app->edit.step_count) {
            app->edit.step_count--;
            const Step* gone = &app->edit.steps[app->edit.step_count];
            if(gone->type == StepText) app->edit.text_used = (uint8_t)gone->key;
        } else {
            flash_msg(app, "Hold Back for menu", 1200);
        }
    } else if(e->key == InputKeyBack && e->type == InputTypeLong) {
        app->mode = ModeFinish;
        app->menu_sel = 0;
    }
}

static void type_input(App* app, const InputEvent* e) {
    const Cell* cell = &cur_row(app)->cells[app->col];

    if(e->key == InputKeyBack) {
        if(e->type == InputTypeShort) {
            Step bksp = {.mods = app->pending_mods, .key = KEY_BKSP};
            send_step(app, &bksp);
            if(!app->pending_mods) typed_erase(app);
            app->pending_mods = 0;
        } else if(e->type == InputTypeLong) {
            app->pending_mods = 0;
            enter_mode(app, ModeList);
        }
    } else if(e->key == InputKeyOk) {
        if(cell->kind == CellPage) {
            if(e->type == InputTypeShort) editor_press_cell(app);
        } else if(cell->kind == CellMod) {
            if(e->type == InputTypeShort) {
                editor_press_cell(app); /* arm / disarm */
            } else if(e->type == InputTypeLong) {
                /* tap the modifier on its own, e.g. the Windows / Cmd key */
                Step tap = {.mods = (uint8_t)(app->pending_mods | cell->code), .key = 0};
                send_step(app, &tap);
                app->pending_mods = 0;
            }
        } else if(e->type == InputTypeShort) {
            keyboard_send(app, cell, 0);
        } else if(e->type == InputTypeLong) {
            keyboard_send(app, cell, MOD_SHIFT);
        }
    } else {
        keys_input(app, e); /* D-pad moves the cursor */
    }
}

static void finish_input(App* app, const InputEvent* e) {
    FinishItem items[4];
    uint8_t n = finish_items(app, items);

    if(e->key == InputKeyUp && is_nav_event(e)) {
        app->menu_sel = app->menu_sel ? (uint8_t)(app->menu_sel - 1) : (uint8_t)(n - 1);
    } else if(e->key == InputKeyDown && is_nav_event(e)) {
        app->menu_sel = (uint8_t)((app->menu_sel + 1) % n);
    } else if(e->key == InputKeyBack && (e->type == InputTypeShort || e->type == InputTypeLong)) {
        app->mode = ModeKeys;
    } else if(e->key == InputKeyOk && e->type == InputTypeShort) {
        switch(items[app->menu_sel]) {
        case FinishSave:
            if(editor_save(app)) enter_mode(app, ModeList);
            break;
        case FinishName:
            app->pending_mods = 0;
            app->mode = ModeName;
            break;
        case FinishDelete:
            editor_delete(app);
            enter_mode(app, ModeList);
            break;
        case FinishDiscard:
            enter_mode(app, ModeList);
            break;
        }
    }
}

static void name_input(App* app, const InputEvent* e) {
    if(e->key == InputKeyBack && e->type == InputTypeLong) {
        app->pending_mods = 0;
        app->mode = ModeFinish;
        app->menu_sel = 0;
        return;
    }
    keys_input(app, e);
}

static void handle_event(App* app, const InputEvent* e) {
    switch(app->mode) {
    case ModeList:
        list_input(app, e);
        break;
    case ModeArrows:
        arrows_input(app, e);
        break;
    case ModeMouse:
        mouse_input(app, e);
        break;
    case ModeType:
        type_input(app, e);
        break;
    case ModeKeys:
        keys_input(app, e);
        break;
    case ModeFinish:
        finish_input(app, e);
        break;
    case ModeName:
        name_input(app, e);
        break;
    }
}

/* ------------------------------------------------------------------------- */
/* Drawing                                                                   */
/* ------------------------------------------------------------------------- */

static void draw_text_right(Canvas* canvas, int x_right, int y, const char* s) {
    canvas_draw_str(canvas, x_right - canvas_string_width(canvas, s), y, s);
}

/* Draw the end of the string if it is too wide. */
static const char* tail_that_fits(Canvas* canvas, const char* s, int max_w) {
    while(*s && canvas_string_width(canvas, s) > max_w) s++;
    return s;
}

static void draw_arrow(Canvas* canvas, int cx, int cy, int dir, bool filled) {
    /* dir: 0 up, 1 down, 2 left, 3 right. 7px tall triangle, apex first. */
    const int n = 6;
    for(int i = 0; i <= n; i++) {
        if(!filled && i != n && i != 0) {
            /* outline: only the two edge pixels of each scanline */
            int a = i;
            switch(dir) {
            case 0:
                canvas_draw_dot(canvas, cx - a, cy - n + i);
                canvas_draw_dot(canvas, cx + a, cy - n + i);
                break;
            case 1:
                canvas_draw_dot(canvas, cx - a, cy + n - i);
                canvas_draw_dot(canvas, cx + a, cy + n - i);
                break;
            case 2:
                canvas_draw_dot(canvas, cx - n + i, cy - a);
                canvas_draw_dot(canvas, cx - n + i, cy + a);
                break;
            default:
                canvas_draw_dot(canvas, cx + n - i, cy - a);
                canvas_draw_dot(canvas, cx + n - i, cy + a);
                break;
            }
            continue;
        }
        switch(dir) {
        case 0:
            canvas_draw_line(canvas, cx - i, cy - n + i, cx + i, cy - n + i);
            break;
        case 1:
            canvas_draw_line(canvas, cx - i, cy + n - i, cx + i, cy + n - i);
            break;
        case 2:
            canvas_draw_line(canvas, cx - n + i, cy - i, cx - n + i, cy + i);
            break;
        default:
            canvas_draw_line(canvas, cx + n - i, cy - i, cx + n - i, cy + i);
            break;
        }
    }
}

static void draw_selected_row(Canvas* canvas, int x, int y, int w, int h, bool selected) {
    if(selected) {
        canvas_draw_box(canvas, x, y, w, h);
        canvas_set_color(canvas, ColorWhite);
    }
}

static void end_selected_row(Canvas* canvas) {
    canvas_set_color(canvas, ColorBlack);
}

static void draw_list(App* app, Canvas* canvas) {
    canvas_set_font(canvas, FontSecondary);
    canvas_draw_str(canvas, 1, 8, "< Mouse");
    draw_text_right(canvas, 127, 8, "Arrows >");
    if(app->connected) {
        canvas_draw_disc(canvas, 64, 5, 3);
    } else {
        canvas_draw_circle(canvas, 64, 5, 3);
    }
    canvas_draw_line(canvas, 0, 10, 127, 10);

    uint8_t total = (uint8_t)(app->count + LIST_EXTRA_ROWS);
    uint8_t first = 0;
    if(total > LIST_VISIBLE_ROWS) {
        int f = (int)app->sel - 2;
        if(f < 0) f = 0;
        if(f > total - LIST_VISIBLE_ROWS) f = total - LIST_VISIBLE_ROWS;
        first = (uint8_t)f;
    }

    char combo[40];
    for(uint8_t i = 0; i < LIST_VISIBLE_ROWS && (uint8_t)(first + i) < total; i++) {
        uint8_t idx = (uint8_t)(first + i);
        int y = 12 + i * 10;
        bool selected = (idx == app->sel);
        draw_selected_row(canvas, 0, y, 124, 10, selected);

        if(idx < app->count) {
            const Shortcut* sc = &app->list[idx];
            canvas_draw_str(canvas, 2, y + 8, sc->name);
            shortcut_to_text(sc, true, combo, sizeof(combo));
            int name_w = canvas_string_width(canvas, sc->name);
            int combo_w = canvas_string_width(canvas, combo);
            if(name_w + combo_w + 8 <= 120) draw_text_right(canvas, 122, y + 8, combo);
        } else if(idx == app->count) {
            canvas_draw_str(canvas, 2, y + 8, "+ New shortcut");
        } else if(idx == app->count + 1) {
            canvas_draw_str(canvas, 2, y + 8, "USB connection");
        } else {
            canvas_draw_str(canvas, 2, y + 8, "Keyboard");
        }
        end_selected_row(canvas);
    }

    if(total > LIST_VISIBLE_ROWS) {
        int track_h = 50;
        int thumb_h = track_h * LIST_VISIBLE_ROWS / total;
        if(thumb_h < 4) thumb_h = 4;
        int range = total - LIST_VISIBLE_ROWS;
        int thumb_y = 12 + (track_h - thumb_h) * first / range;
        canvas_draw_line(canvas, 126, 12, 126, 12 + track_h - 1);
        canvas_draw_box(canvas, 125, thumb_y, 3, thumb_h);
    }
}

static void draw_arrows(App* app, Canvas* canvas) {
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str_aligned(canvas, 64, 1, AlignCenter, AlignTop, "Arrow keys");
    canvas_set_font(canvas, FontSecondary);

    draw_arrow(canvas, 64, 21, 0, app->held & HELD_UP);
    draw_arrow(canvas, 64, 47, 1, app->held & HELD_DOWN);
    draw_arrow(canvas, 45, 34, 2, app->held & HELD_LEFT);
    draw_arrow(canvas, 83, 34, 3, app->held & HELD_RIGHT);

    bool ok = app->held & HELD_OK;
    if(ok) {
        canvas_draw_box(canvas, 56, 27, 16, 14);
        canvas_set_color(canvas, ColorWhite);
    } else {
        canvas_draw_frame(canvas, 56, 27, 16, 14);
    }
    canvas_draw_str_aligned(canvas, 64, 34, AlignCenter, AlignCenter, "OK");
    canvas_set_color(canvas, ColorBlack);

    char back[32];
    char line[48];
    step_to_text(&app->back_step, true, back, sizeof(back));
    snprintf(line, sizeof(line), "Back: %s", back);
    canvas_draw_str(canvas, 1, 63, line);
    draw_text_right(canvas, 127, 63, "Hold: list");
}

static void draw_mouse(App* app, Canvas* canvas) {
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str_aligned(canvas, 64, 1, AlignCenter, AlignTop, "Mouse");
    canvas_set_font(canvas, FontSecondary);

    canvas_draw_rframe(canvas, 54, 13, 20, 28, 6);
    canvas_draw_line(canvas, 64, 13, 64, 25);
    canvas_draw_line(canvas, 54, 25, 73, 25);
    if(app->held & HELD_OK) canvas_draw_box(canvas, 55, 14, 9, 11);
    if(furi_get_tick() < app->right_flash_until) canvas_draw_box(canvas, 65, 14, 8, 11);

    /* movement hints either side of the mouse */
    draw_arrow(canvas, 24, 27, 2, app->held & HELD_LEFT);
    draw_arrow(canvas, 104, 27, 3, app->held & HELD_RIGHT);
    draw_arrow(canvas, 64, 51, 1, app->held & HELD_DOWN);
    if(app->held & HELD_UP) {
        draw_arrow(canvas, 64, 12, 0, true);
    }

    canvas_draw_str(canvas, 1, 62, "OK: left  Back: right");
    draw_text_right(canvas, 127, 62, "Hold: list");
}

static void draw_grid(App* app, Canvas* canvas) {
    canvas_set_font(canvas, FontKeyboard);
    const Page* page = &pages[app->page];
    for(uint8_t r = 0; r < page->count; r++) {
        const Row* row = &page->rows[r];
        int x = 0;
        int y = GRID_Y0 + r * GRID_ROW_H;
        for(uint8_t c = 0; c < row->count; c++) {
            const Cell* cell = &row->cells[c];
            int w = cell_width(cell);
            bool cursor = (r == app->row && c == app->col);
            bool active = (cell->kind == CellMod) && (app->pending_mods & cell->code);

            if(cursor) {
                canvas_draw_box(canvas, x, y, w, GRID_ROW_H);
                canvas_set_color(canvas, ColorWhite);
            } else if(active) {
                canvas_draw_frame(canvas, x, y, w, GRID_ROW_H);
            }
            /* The live keyboard shows lower case / shifted symbols like a real one. */
            const char* label = cell->label;
            char one[2] = {0, 0};
            if(app->mode == ModeType && cell->kind == CellKey && label[1] == 0) {
                one[0] = key_char(label[0], app->pending_mods & MOD_SHIFT);
                label = one;
            }
            int tw = canvas_string_width(canvas, label);
            canvas_draw_str(canvas, x + (w - tw) / 2, y + 7, label);
            canvas_set_color(canvas, ColorBlack);
            x += w;
        }
    }
}

static void draw_keys(App* app, Canvas* canvas) {
    char text[200];
    canvas_set_font(canvas, FontSecondary);
    if(app->mode == ModeName) {
        snprintf(text, sizeof(text), "Name: %s_", app->edit.name);
        canvas_draw_str(canvas, 1, 8, tail_that_fits(canvas, text, 126));
    } else {
        editor_preview(app, text, sizeof(text));
        if(text[0] == 0) {
            canvas_draw_str(canvas, 1, 8, "Hold Back = menu");
        } else {
            canvas_draw_str(canvas, 1, 8, tail_that_fits(canvas, text, 126));
        }
    }
    draw_grid(app, canvas);
}

static void draw_type(App* app, Canvas* canvas) {
    char text[64];
    char mods[24];
    canvas_set_font(canvas, FontSecondary);
    if(app->connected) {
        canvas_draw_disc(canvas, 3, 4, 3);
    } else {
        canvas_draw_circle(canvas, 3, 4, 3);
    }
    mods_to_text(app->pending_mods, true, mods, sizeof(mods));
    if(app->pending_mods) {
        snprintf(text, sizeof(text), "%s", mods);
    } else if(app->typed[0]) {
        snprintf(text, sizeof(text), "%s_", app->typed);
    } else {
        snprintf(text, sizeof(text), "Hold Back = exit");
    }
    canvas_draw_str(canvas, 10, 8, tail_that_fits(canvas, text, 117));
    draw_grid(app, canvas);
}

static void draw_finish(App* app, Canvas* canvas) {
    char text[200];
    canvas_set_font(canvas, FontSecondary);
    editor_preview(app, text, sizeof(text));
    canvas_draw_str(canvas, 1, 8, text[0] ? tail_that_fits(canvas, text, 126) : "(empty)");
    canvas_draw_line(canvas, 0, 10, 127, 10);

    FinishItem items[4];
    uint8_t n = finish_items(app, items);
    for(uint8_t i = 0; i < n; i++) {
        int y = 13 + i * 11;
        bool selected = (i == app->menu_sel);
        draw_selected_row(canvas, 0, y, 128, 11, selected);
        switch(items[i]) {
        case FinishSave:
            canvas_draw_str(canvas, 3, y + 9, "Save shortcut");
            break;
        case FinishName:
            snprintf(
                text, sizeof(text), "Name: %s", app->edit.name[0] ? app->edit.name : "(auto)");
            canvas_draw_str(canvas, 3, y + 9, tail_that_fits(canvas, text, 120));
            break;
        case FinishDelete:
            canvas_draw_str(canvas, 3, y + 9, "Delete shortcut");
            break;
        case FinishDiscard:
            canvas_draw_str(canvas, 3, y + 9, "Discard changes");
            break;
        }
        end_selected_row(canvas);
    }
    canvas_draw_str(canvas, 1, 63, "Back: keep editing");
}

static void draw_flash(App* app, Canvas* canvas) {
    if(app->flash_until == 0 || furi_get_tick() >= app->flash_until) return;
    canvas_set_font(canvas, FontSecondary);
    int w = canvas_string_width(canvas, app->flash) + 10;
    if(w > 124) w = 124;
    int x = (128 - w) / 2;
    canvas_set_color(canvas, ColorWhite);
    canvas_draw_box(canvas, x, 26, w, 14);
    canvas_set_color(canvas, ColorBlack);
    canvas_draw_frame(canvas, x, 26, w, 14);
    canvas_draw_str_aligned(canvas, 64, 33, AlignCenter, AlignCenter, app->flash);
}

static void draw_cb(Canvas* canvas, void* ctx) {
    App* app = ctx;
    furi_mutex_acquire(app->mutex, FuriWaitForever);

    canvas_clear(canvas);
    canvas_set_color(canvas, ColorBlack);
    switch(app->mode) {
    case ModeList:
        draw_list(app, canvas);
        break;
    case ModeArrows:
        draw_arrows(app, canvas);
        break;
    case ModeMouse:
        draw_mouse(app, canvas);
        break;
    case ModeType:
        draw_type(app, canvas);
        break;
    case ModeKeys:
    case ModeName:
        draw_keys(app, canvas);
        break;
    case ModeFinish:
        draw_finish(app, canvas);
        break;
    }
    draw_flash(app, canvas);

    furi_mutex_release(app->mutex);
}

/* ------------------------------------------------------------------------- */
/* Glue                                                                      */
/* ------------------------------------------------------------------------- */

static void input_cb(InputEvent* event, void* ctx) {
    App* app = ctx;
    furi_message_queue_put(app->queue, event, 100);
}

static void usb_status_cb(bool connected, void* ctx) {
    App* app = ctx;
    app->connected = connected;
    if(app->view_port) view_port_update(app->view_port);
}

int32_t usb_shortcuts_app(void* p) {
    UNUSED(p);
    App* app = malloc(sizeof(App));
    memset(app, 0, sizeof(App));
    app->running = true;
    app->mode = ModeList;
    app->edit_index = -1;
    app->mutex = furi_mutex_alloc(FuriMutexTypeNormal);
    app->queue = furi_message_queue_alloc(16, sizeof(InputEvent));
    load_config(app);
    if(app->bad_lines) flash_msg(app, "Check shortcuts.txt", 3000);
    app->usb_mode_prev = furi_hal_usb_get_config();
    furi_hal_usb_unlock();
    if(!furi_hal_usb_set_config(&usb_hid, NULL)) {
        FURI_LOG_E(TAG, "Failed to enable USB HID mode");
        furi_message_queue_free(app->queue);
        furi_mutex_free(app->mutex);
        free(app);
        return -1;
    }
    app->usb_configured = true;
    furi_hal_hid_set_state_callback(usb_status_cb, app);
    app->connected = furi_hal_hid_is_connected();
    app->view_port = view_port_alloc();
    view_port_draw_callback_set(app->view_port, draw_cb, app);
    view_port_input_callback_set(app->view_port, input_cb, app);
    app->gui = furi_record_open(RECORD_GUI);
    gui_add_view_port(app->gui, app->view_port, GuiLayerFullscreen);
    InputEvent event;
    while(app->running) {
        bool mouse_moving = (app->mode == ModeMouse) && (app->held & HELD_DIRS);
        FuriStatus status = furi_message_queue_get(app->queue, &event, mouse_moving ? 10 : 100);
        furi_mutex_acquire(app->mutex, FuriWaitForever);
        if(status == FuriStatusOk) handle_event(app, &event);
        mouse_tick(app);
        if(app->flash_until && furi_get_tick() >= app->flash_until) app->flash_until = 0;
        furi_mutex_release(app->mutex);
        view_port_update(app->view_port);
    }
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    hid_release_all(app);
    furi_mutex_release(app->mutex);
    furi_hal_hid_set_state_callback(NULL, NULL);
    if(app->usb_configured && app->usb_mode_prev) {
        furi_hal_usb_set_config(app->usb_mode_prev, NULL);
    }
    gui_remove_view_port(app->gui, app->view_port);
    view_port_free(app->view_port);
    furi_record_close(RECORD_GUI);
    furi_message_queue_free(app->queue);
    furi_mutex_free(app->mutex);
    free(app);
    return 0;
}
