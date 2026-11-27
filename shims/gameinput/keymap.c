/* Keyboard -> virtual gamepad map for gameinput.dll (MIT OR Apache-2.0).
 *
 * Spec: entries separated by ';' or newlines, '#' starts a comment.
 *   TARGET=KEY[|KEY...]   replace TARGET's keys (empty right side unbinds)
 *   clear                 unbind every target
 * Targets: A B X Y LB RB LT RT VIEW MENU LS RS DUP DDOWN DLEFT DRIGHT
 *          LX- LX+ LY- LY+ RX- RX+ RY- RY+   (Y+ is up)
 * Keys: letters, digits, F1-F24, NUM0-NUM9, named keys (ENTER, ESC, SPACE,
 *       TAB, BACKSPACE, UP, DOWN, LEFT, RIGHT, LSHIFT, RSHIFT, LCTRL, RCTRL,
 *       LALT, RALT, ...) or a virtual-key code as 0xNN.
 */
#include "vispot_shim.h"
#include "keymap.h"
#include <ctype.h>
#include <string.h>

static const char *const target_names[KM_COUNT] = {
    "A", "B", "X", "Y", "LB", "RB", "VIEW", "MENU", "LS", "RS",
    "DUP", "DDOWN", "DLEFT", "DRIGHT", "LT", "RT",
    "LX-", "LX+", "LY-", "LY+", "RX-", "RX+", "RY-", "RY+",
};

static const uint32_t target_button[KM_LT] = {
    GI_PAD_A, GI_PAD_B, GI_PAD_X, GI_PAD_Y, GI_PAD_LB, GI_PAD_RB, GI_PAD_VIEW, GI_PAD_MENU,
    GI_PAD_LS, GI_PAD_RS, GI_PAD_DUP, GI_PAD_DDOWN, GI_PAD_DLEFT, GI_PAD_DRIGHT,
};

static const struct { const char *name; uint8_t vk; } key_names[] = {
    {"ENTER", VK_RETURN}, {"RETURN", VK_RETURN}, {"ESC", VK_ESCAPE}, {"ESCAPE", VK_ESCAPE},
    {"SPACE", VK_SPACE}, {"TAB", VK_TAB}, {"BACKSPACE", VK_BACK}, {"BACK", VK_BACK},
    {"UP", VK_UP}, {"DOWN", VK_DOWN}, {"LEFT", VK_LEFT}, {"RIGHT", VK_RIGHT},
    {"LSHIFT", VK_LSHIFT}, {"RSHIFT", VK_RSHIFT}, {"LCTRL", VK_LCONTROL}, {"RCTRL", VK_RCONTROL},
    {"LALT", VK_LMENU}, {"RALT", VK_RMENU}, {"INSERT", VK_INSERT}, {"DELETE", VK_DELETE},
    {"HOME", VK_HOME}, {"END", VK_END}, {"PGUP", VK_PRIOR}, {"PGDN", VK_NEXT},
    {"CAPSLOCK", VK_CAPITAL}, {"MINUS", VK_OEM_MINUS}, {"EQUALS", VK_OEM_PLUS},
    {"COMMA", VK_OEM_COMMA}, {"PERIOD", VK_OEM_PERIOD}, {"SLASH", VK_OEM_2},
    {"SEMICOLON", VK_OEM_1}, {"QUOTE", VK_OEM_7}, {"LBRACKET", VK_OEM_4},
    {"RBRACKET", VK_OEM_6}, {"BACKSLASH", VK_OEM_5}, {"GRAVE", VK_OEM_3},
};

void vs_keymap_defaults(vs_keymap *m) {
    static const char defaults[] =
        "A=ENTER|SPACE; B=ESC; X=E; Y=Y; LB=Q; RB=R; LT=Z; RT=C; VIEW=TAB; MENU=BACKSPACE;"
        "LS=LSHIFT; RS=V; DUP=1; DDOWN=2; DLEFT=3; DRIGHT=4;"
        "LX-=A; LX+=D; LY-=S; LY+=W; RX-=LEFT; RX+=RIGHT; RY-=DOWN; RY+=UP";
    memset(m, 0, sizeof *m);
    vs_keymap_parse(m, defaults);
}

static int key_from_name(const char *s) {
    size_t n = strlen(s);
    if (n == 1 && isalnum((unsigned char)s[0])) return toupper((unsigned char)s[0]);
    if (n > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        char *end;
        unsigned long v = strtoul(s + 2, &end, 16);
        return (*end || v == 0 || v > 0xfe) ? -1 : (int)v;
    }
    if ((s[0] == 'F' || s[0] == 'f') && n <= 3 && isdigit((unsigned char)s[1])) {
        int f = atoi(s + 1);
        return f >= 1 && f <= 24 ? VK_F1 + f - 1 : -1;
    }
    if (n == 4 && !_strnicmp(s, "NUM", 3) && isdigit((unsigned char)s[3])) return VK_NUMPAD0 + s[3] - '0';
    for (size_t i = 0; i < sizeof key_names / sizeof key_names[0]; i++)
        if (!_stricmp(s, key_names[i].name)) return key_names[i].vk;
    return -1;
}

static void trim(char *s) {
    char *p = s;
    while (*p && isspace((unsigned char)*p)) p++;
    memmove(s, p, strlen(p) + 1);
    size_t n = strlen(s);
    while (n && isspace((unsigned char)s[n - 1])) s[--n] = 0;
}

static int parse_entry(vs_keymap *m, char *e) {
    char *hash = strchr(e, '#');
    if (hash) *hash = 0;
    trim(e);
    if (!*e) return 0;
    if (!_stricmp(e, "clear")) { memset(m, 0, sizeof *m); return 0; }
    char *eq = strchr(e, '=');
    if (!eq) return 1;
    *eq = 0;
    trim(e);
    int t = -1;
    for (int i = 0; i < KM_COUNT; i++)
        if (!_stricmp(e, target_names[i])) t = i;
    if (t < 0) return 1;
    uint8_t keys[KM_KEYS] = {0};
    int nk = 0, bad = 0;
    char *save = NULL;
    for (char *k = strtok_r(eq + 1, "|", &save); k; k = strtok_r(NULL, "|", &save)) {
        trim(k);
        if (!*k) continue;
        int vk = key_from_name(k);
        if (vk < 0 || nk == KM_KEYS) { bad = 1; continue; }
        keys[nk++] = (uint8_t)vk;
    }
    memcpy(m->vk[t], keys, sizeof keys);
    return bad;
}

int vs_keymap_parse(vs_keymap *m, const char *spec) {
    size_t n = strlen(spec);
    char *buf = HeapAlloc(GetProcessHeap(), 0, n + 1);
    if (!buf) return 1;
    memcpy(buf, spec, n + 1);
    int bad = 0;
    char *save = NULL;
    for (char *e = strtok_r(buf, ";\r\n", &save); e; e = strtok_r(NULL, ";\r\n", &save)) {
        int b = parse_entry(m, e);
        if (b) vs_log("gameinput: keymap: ignoring bad entry near '%s'", e);
        bad += b;
    }
    HeapFree(GetProcessHeap(), 0, buf);
    return bad;
}

static char *read_env(const char *name) {
    DWORD n = GetEnvironmentVariableA(name, NULL, 0);
    if (!n) return NULL;
    char *b = HeapAlloc(GetProcessHeap(), 0, n);
    if (b && GetEnvironmentVariableA(name, b, n) != n - 1) { HeapFree(GetProcessHeap(), 0, b); b = NULL; }
    return b;
}

static void load_file(vs_keymap *m, const char *path) {
    char win[MAX_PATH + 4];
    /* Unix paths are reached through Wine's Z: drive. */
    if (path[0] == '/') {
        snprintf(win, sizeof win, "Z:%s", path);
        for (char *p = win; *p; p++) if (*p == '/') *p = '\\';
        path = win;
    }
    HANDLE h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) { vs_log("gameinput: keymap: cannot open %s", path); return; }
    char buf[8192];
    DWORD got = 0;
    BOOL ok = ReadFile(h, buf, sizeof buf - 1, &got, NULL);
    CloseHandle(h);
    if (!ok) return;
    buf[got] = 0;
    vs_keymap_parse(m, buf);
    VS_INFO("gameinput: keymap: loaded %s", path);
}

void vs_keymap_load(vs_keymap *m) {
    vs_keymap_defaults(m);
    char *f = read_env("VISPOT_INPUT_MAP_FILE");
    if (f) { if (*f) load_file(m, f); HeapFree(GetProcessHeap(), 0, f); }
    char *s = read_env("VISPOT_INPUT_MAP");
    if (s) { vs_keymap_parse(m, s); HeapFree(GetProcessHeap(), 0, s); }
}

static int any_down(const vs_keymap *m, int t, const uint8_t down[256]) {
    for (int i = 0; i < KM_KEYS; i++)
        if (m->vk[t][i] && down[m->vk[t][i]]) return 1;
    return 0;
}

void vs_keymap_apply(const vs_keymap *m, const uint8_t down[256], gi_gamepad_state *p) {
    memset(p, 0, sizeof *p);
    for (int t = 0; t < KM_LT; t++)
        if (any_down(m, t, down)) p->buttons |= target_button[t];
    p->leftTrigger = (float)any_down(m, KM_LT, down);
    p->rightTrigger = (float)any_down(m, KM_RT, down);
    p->leftThumbstickX = (float)(any_down(m, KM_LXP, down) - any_down(m, KM_LXN, down));
    p->leftThumbstickY = (float)(any_down(m, KM_LYP, down) - any_down(m, KM_LYN, down));
    p->rightThumbstickX = (float)(any_down(m, KM_RXP, down) - any_down(m, KM_RXN, down));
    p->rightThumbstickY = (float)(any_down(m, KM_RYP, down) - any_down(m, KM_RYN, down));
}

/* Gamepad button bit for a target name ("A", "MENU", "DDOWN", ...), 0 if none. */
uint32_t vs_keymap_button(const char *name, size_t len) {
    for (int i = 0; i < KM_LT; i++)
        if (strlen(target_names[i]) == len && !_strnicmp(target_names[i], name, len)) return target_button[i];
    return 0;
}
