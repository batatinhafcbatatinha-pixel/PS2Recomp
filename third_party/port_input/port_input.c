/* port_input: see port_input.h. */
#include "port_input.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if !defined(_WIN32)
#include <strings.h>
#define _stricmp strcasecmp
#define _strnicmp strncasecmp
#endif

#if defined(_WIN32)
#include <windows.h>

/* SDL's own numbers and shapes, so that no SDL header is needed to build. */
#define SDL_INIT_JOYSTICK 0x200u
#define SDL_INIT_GAMEPAD 0x2000u
#define SDL_JOYSTICK_TYPE_GAMEPAD 1
#define SDL_JOYSTICK_TYPE_WHEEL 2
enum { SDL_PAD_SOUTH, SDL_PAD_EAST, SDL_PAD_WEST, SDL_PAD_NORTH, SDL_PAD_BACK, SDL_PAD_GUIDE, SDL_PAD_START,
       SDL_PAD_LEFT_STICK, SDL_PAD_RIGHT_STICK, SDL_PAD_LEFT_SHOULDER, SDL_PAD_RIGHT_SHOULDER, SDL_PAD_DPAD_UP,
       SDL_PAD_DPAD_DOWN, SDL_PAD_DPAD_LEFT, SDL_PAD_DPAD_RIGHT };
enum { SDL_HAT_UP = 1, SDL_HAT_RIGHT = 2, SDL_HAT_DOWN = 4, SDL_HAT_LEFT = 8 };
typedef struct { uint8_t data[16]; } SdlGuid;
typedef struct SdlPad SdlPad;
typedef struct SdlStick SdlStick;

static struct {
    uint8_t (*Init)(uint32_t);          /* SDL3 bool: one byte */
    uint8_t (*SetHint)(const char *, const char *);
    int (*AddMappingsFromFile)(const char *);
    int (*AddMapping)(const char *);
    void (*UpdateGamepads)(void);
    void (*UpdateJoysticks)(void);
    void (*FlushEvents)(uint32_t, uint32_t);
    uint32_t *(*GetJoysticks)(int *);
    uint8_t (*IsGamepad)(uint32_t);
    const char *(*NameForId)(uint32_t);
    SdlGuid (*GuidForId)(uint32_t);
    void (*GuidToString)(SdlGuid, char *, int);
    int (*TypeForId)(uint32_t);
    SdlPad *(*OpenPad)(uint32_t);
    void (*ClosePad)(SdlPad *);
    uint8_t (*PadButton)(SdlPad *, int);
    int16_t (*PadAxis)(SdlPad *, int);
    uint8_t (*RumblePad)(SdlPad *, uint16_t, uint16_t, uint32_t);
    SdlStick *(*OpenStick)(uint32_t);
    void (*CloseStick)(SdlStick *);
    int16_t (*StickAxis)(SdlStick *, int);
    uint8_t (*StickButton)(SdlStick *, int);
    uint8_t (*StickHat)(SdlStick *, int);
    int (*StickAxes)(SdlStick *);
    int (*StickButtons)(SdlStick *);
    int (*StickHats)(SdlStick *);
    uint8_t (*RumbleStick)(SdlStick *, uint16_t, uint16_t, uint32_t);
    void (*Free)(void *);
} sdl;
static int g_running;

/* A connected controller: a gamepad SDL knows the buttons of, or a raw joystick (a wheel, an unknown pad). */
typedef struct {
    uint32_t id;
    SdlPad *pad;
    SdlStick *stick;
    int wheel;
    char name[96], guid[40];
} Device;
#define MAX_DEVICES 16
static Device g_devices[MAX_DEVICES];
static int g_device_count;
static int g_players[PORT_INPUT_PADS];      /* device index per player, -1 none */
static PortPad g_pads[PORT_INPUT_PADS];
static volatile LONG g_rumble[PORT_INPUT_PADS];   /* low << 16 | high, wanted */
static uint32_t g_rumble_sent[PORT_INPUT_PADS];
static DWORD g_rumble_renew[PORT_INPUT_PADS], g_scan_at;
#endif

/* ---------------------------------------------------------------- settings */

static PortInputSettings g_set = {1, 100, 12, 100, 5, 100, 100, 2};
static char g_controller[40] = "auto";
static int g_wheel_axes[3] = {0, 2, 3}, g_pedals_full_at_min = 1, g_wheel_linearity = 100;
static uint32_t g_wheel_buttons[32];

/* One wheel's own settings (keys "wheel_<name>.<GUID>"), over the general wheel_* ones; -1 = not set. Several wheels
 * can be connected, each with its own axes, buttons and feel. */
typedef struct {
    char guid[40];
    int sensitivity, deadzone, linearity, axes[3], pedals_full_at_min, has_buttons;
    uint32_t buttons[32];
} WheelSet;
#define MAX_WHEELS 8
static WheelSet g_wheels[MAX_WHEELS];
static int g_wheel_count;

static WheelSet *wheel_for(const char *guid, int create)
{
    for (int i = 0; i < g_wheel_count; i++)
        if (!_stricmp(g_wheels[i].guid, guid))
            return &g_wheels[i];
    if (!create || g_wheel_count >= MAX_WHEELS)
        return NULL;
    WheelSet *w = &g_wheels[g_wheel_count++];
    memset(w, 0, sizeof *w);
    snprintf(w->guid, sizeof w->guid, "%s", guid);
    w->sensitivity = w->deadzone = w->linearity = w->axes[0] = w->axes[1] = w->axes[2] = w->pedals_full_at_min = -1;
    return w;
}
#define MAX_MAPPINGS 32
static char g_mappings[MAX_MAPPINGS][512];
static int g_mapping_count;

static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

static uint32_t button_word(const char *w)
{
    static const struct { const char *name; uint32_t bit; } names[] = {
        {"a", PORT_BTN_A}, {"b", PORT_BTN_B}, {"x", PORT_BTN_X}, {"y", PORT_BTN_Y}, {"lb", PORT_BTN_LB},
        {"rb", PORT_BTN_RB}, {"back", PORT_BTN_BACK}, {"start", PORT_BTN_START}, {"ls", PORT_BTN_LS},
        {"rs", PORT_BTN_RS}, {"up", PORT_BTN_UP}, {"down", PORT_BTN_DOWN}, {"left", PORT_BTN_LEFT},
        {"right", PORT_BTN_RIGHT}, {"guide", PORT_BTN_GUIDE}, {"lt", PORT_BTN_LT}, {"rt", PORT_BTN_RT}};
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
        if (!_stricmp(w, names[i].name))
            return names[i].bit;
    return 0;
}

/* "a,b,x,none,..." : what each of the wheel's buttons is, by its number ("none": nothing). */
static void set_wheel_buttons_to(uint32_t *out, const char *list)
{
    char copy[512];
    int n = 0;
    memset(out, 0, 32 * sizeof *out);
    snprintf(copy, sizeof copy, "%s", list);
    for (char *tok = strtok(copy, ", "); tok && n < 32; tok = strtok(NULL, ", "))
        out[n++] = button_word(tok);
}

static void set_wheel_buttons(const char *list) { set_wheel_buttons_to(g_wheel_buttons, list); }

/* wheel_<name>.<GUID> = value: one wheel's own setting. */
static void read_wheel_key(const char *name, const char *guid, const char *value, int v)
{
    WheelSet *w = wheel_for(guid, 1);
    if (!w) return;
    if (!_stricmp(name, "wheel_sensitivity")) w->sensitivity = clampi(v, 10, 300);
    else if (!_stricmp(name, "wheel_deadzone")) w->deadzone = clampi(v, 0, 30);
    else if (!_stricmp(name, "wheel_linearity")) w->linearity = clampi(v, 50, 300);
    else if (!_stricmp(name, "wheel_steering_axis")) w->axes[0] = clampi(v, 0, 15);
    else if (!_stricmp(name, "wheel_throttle_axis")) w->axes[1] = clampi(v, 0, 15);
    else if (!_stricmp(name, "wheel_brake_axis")) w->axes[2] = clampi(v, 0, 15);
    else if (!_stricmp(name, "wheel_pedals_full_at_min")) w->pedals_full_at_min = v != 0;
    else if (!_stricmp(name, "wheel_buttons")) { set_wheel_buttons_to(w->buttons, value); w->has_buttons = 1; }
}

static char *trim(char *s)
{
    while (*s == ' ' || *s == '\t') s++;
    char *e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n')) *--e = 0;
    return s;
}

static void read_settings(const char *path)
{
    FILE *f = path ? fopen(path, "r") : NULL;
    char line[1024];
    int in_section = 0;
    if (!f)
        return;
    while (fgets(line, sizeof line, f)) {
        char *s = trim(line), *eq;
        if (!*s || *s == ';' || *s == '#')
            continue;
        if (*s == '[') {
            in_section = !_strnicmp(s, "[input]", 7);
            continue;
        }
        if (!in_section || !(eq = strchr(s, '=')))
            continue;
        *eq = 0;
        char *key = trim(s), *value = trim(eq + 1);
        int v = atoi(value);
        char *dot = strchr(key, '.');
        if (dot && !_strnicmp(key, "wheel_", 6)) {
            *dot = 0;
            if (*value) read_wheel_key(key, dot + 1, value, v);
            continue;
        }
        if (!_stricmp(key, "controller")) snprintf(g_controller, sizeof g_controller, "%s", value);
        else if (!_stricmp(key, "vibration")) g_set.vibration = v != 0;
        else if (!_stricmp(key, "vibration_strength")) g_set.vibration_strength = clampi(v, 0, 200);
        else if (!_stricmp(key, "stick_deadzone")) g_set.stick_deadzone = clampi(v, 0, 50);
        else if (!_stricmp(key, "stick_sensitivity")) g_set.stick_sensitivity = clampi(v, 10, 300);
        else if (!_stricmp(key, "trigger_deadzone")) g_set.trigger_deadzone = clampi(v, 0, 50);
        else if (!_stricmp(key, "mouse_sensitivity")) g_set.mouse_sensitivity = clampi(v, 10, 500);
        else if (!_stricmp(key, "wheel_sensitivity")) g_set.wheel_sensitivity = clampi(v, 10, 300);
        else if (!_stricmp(key, "wheel_deadzone")) g_set.wheel_deadzone = clampi(v, 0, 30);
        else if (!_stricmp(key, "wheel_linearity")) g_wheel_linearity = clampi(v, 50, 300);
        else if (!_stricmp(key, "wheel_steering_axis")) g_wheel_axes[0] = clampi(v, 0, 15);
        else if (!_stricmp(key, "wheel_throttle_axis")) g_wheel_axes[1] = clampi(v, 0, 15);
        else if (!_stricmp(key, "wheel_brake_axis")) g_wheel_axes[2] = clampi(v, 0, 15);
        else if (!_stricmp(key, "wheel_pedals_full_at_min")) g_pedals_full_at_min = v != 0;
        else if (!_stricmp(key, "wheel_buttons")) set_wheel_buttons(value);
        else if (!_strnicmp(key, "mapping.", 8) && g_mapping_count < MAX_MAPPINGS && strlen(value) < 512)
            snprintf(g_mappings[g_mapping_count++], 512, "%s", value);
    }
    fclose(f);
}

const PortInputSettings *port_input_settings(void) { return &g_set; }

/* ---------------------------------------------------------------- shaping */

/* A stick: radial dead zone, the rest rescaled to the full range, then the sensitivity. */
static void shape_stick(float *x, float *y, int deadzone, int sensitivity)
{
    float m = sqrtf(*x * *x + *y * *y), dz = deadzone / 100.0f;
    if (m <= dz || m <= 0.0f) {
        *x = *y = 0.0f;
        return;
    }
    float scaled = (m - dz) / (1.0f - dz) * (sensitivity / 100.0f);
    if (scaled > 1.0f) scaled = 1.0f;
    *x = *x / m * scaled;
    *y = *y / m * scaled;
    if (*x > 1.0f) *x = 1.0f; else if (*x < -1.0f) *x = -1.0f;
    if (*y > 1.0f) *y = 1.0f; else if (*y < -1.0f) *y = -1.0f;
}

/* The steering a game sees from the wheel's -1..1: the dead zone in the middle, the curve (100 = straight; more is
 * gentler near the centre and quicker towards the ends), then the sensitivity (more turns fully with less rotation). */
float port_input_shape_wheel(float steer, int deadzone, int sensitivity, int linearity)
{
    float dz = deadzone / 100.0f, mag = fabsf(steer);
    if (mag <= dz)
        return 0.0f;
    float t = (mag - dz) / (1.0f - dz);
    if (t > 1.0f) t = 1.0f;
    if (linearity != 100)
        t = powf(t, linearity / 100.0f);
    t *= sensitivity / 100.0f;
    if (t > 1.0f) t = 1.0f;
    return steer > 0 ? t : -t;
}

static float shape_trigger(float t)
{
    float dz = g_set.trigger_deadzone / 100.0f;
    return t <= dz ? 0.0f : (t - dz) / (1.0f - dz);
}

#if defined(_WIN32)
/* ---------------------------------------------------------------- SDL */

static void *(*g_sdl_resolver)(const char *name);

void port_input_set_sdl_resolver(void *(*resolve)(const char *name))
{
    g_sdl_resolver = resolve;
}

static int load_sdl(const char *dir)
{
    char path[MAX_PATH];
    HMODULE lib = NULL;
    snprintf(path, sizeof path, "%s%sSDL3.dll", dir ? dir : "", dir && *dir ? "\\" : "");
    if (!g_sdl_resolver && !(lib = LoadLibraryExA(path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH)))
        return 0;
    int ok = 1;
    /* The host's own SDL3 (port_input_set_sdl_resolver), or SDL3.dll next to the game. */
#define BIND(field, name) do { \
        *(void **)&sdl.field = g_sdl_resolver ? g_sdl_resolver(name) : (void *)GetProcAddress(lib, name); \
        ok = ok && sdl.field; \
    } while (0)
    BIND(Init, "SDL_Init"); BIND(SetHint, "SDL_SetHint"); BIND(AddMappingsFromFile, "SDL_AddGamepadMappingsFromFile");
    BIND(AddMapping, "SDL_AddGamepadMapping"); BIND(UpdateGamepads, "SDL_UpdateGamepads");
    BIND(UpdateJoysticks, "SDL_UpdateJoysticks"); BIND(FlushEvents, "SDL_FlushEvents");
    BIND(GetJoysticks, "SDL_GetJoysticks"); BIND(IsGamepad, "SDL_IsGamepad");
    BIND(NameForId, "SDL_GetJoystickNameForID"); BIND(GuidForId, "SDL_GetJoystickGUIDForID");
    BIND(GuidToString, "SDL_GUIDToString"); BIND(TypeForId, "SDL_GetJoystickTypeForID");
    BIND(OpenPad, "SDL_OpenGamepad"); BIND(ClosePad, "SDL_CloseGamepad"); BIND(PadButton, "SDL_GetGamepadButton");
    BIND(PadAxis, "SDL_GetGamepadAxis"); BIND(RumblePad, "SDL_RumbleGamepad");
    BIND(OpenStick, "SDL_OpenJoystick"); BIND(CloseStick, "SDL_CloseJoystick"); BIND(StickAxis, "SDL_GetJoystickAxis");
    BIND(StickButton, "SDL_GetJoystickButton"); BIND(StickHat, "SDL_GetJoystickHat");
    BIND(StickAxes, "SDL_GetNumJoystickAxes"); BIND(StickButtons, "SDL_GetNumJoystickButtons");
    BIND(StickHats, "SDL_GetNumJoystickHats"); BIND(RumbleStick, "SDL_RumbleJoystick"); BIND(Free, "SDL_free");
#undef BIND
    if (!ok)
        return 0;
    /* The window is the runtime's: controllers work without an SDL window, on SDL's own thread. */
    sdl.SetHint("SDL_JOYSTICK_ALLOW_BACKGROUND_EVENTS", "1");
    sdl.SetHint("SDL_JOYSTICK_THREAD", "1");
    if (!sdl.Init(SDL_INIT_GAMEPAD | SDL_INIT_JOYSTICK))
        return 0;
    snprintf(path, sizeof path, "%s%sgamecontrollerdb.txt", dir ? dir : "", dir && *dir ? "\\" : "");
    sdl.AddMappingsFromFile(path);
    for (int i = 0; i < g_mapping_count; i++)
        sdl.AddMapping(g_mappings[i]);   /* the player's remaps win over the database */
    return 1;
}

static void close_device(Device *d)
{
    if (d->pad) sdl.ClosePad(d->pad);
    if (d->stick) sdl.CloseStick(d->stick);
    memset(d, 0, sizeof *d);
}

/* Keeps g_devices in step with what is connected, twice a second, then deals the players out: the chosen
 * controller first, the rest in the order they came. */
static void scan(void)
{
    int count = 0;
    uint32_t *ids = sdl.GetJoysticks(&count);
    for (int i = 0; i < g_device_count; i++) {
        int still = 0;
        for (int k = 0; ids && k < count; k++) still = still || ids[k] == g_devices[i].id;
        if (!still) {
            close_device(&g_devices[i]);
            g_devices[i] = g_devices[--g_device_count];
            memset(&g_devices[g_device_count], 0, sizeof(Device));
            i--;
        }
    }
    for (int k = 0; ids && k < count && g_device_count < MAX_DEVICES; k++) {
        int known = 0;
        for (int i = 0; i < g_device_count; i++) known = known || g_devices[i].id == ids[k];
        if (known)
            continue;
        Device *d = &g_devices[g_device_count];
        memset(d, 0, sizeof *d);
        d->id = ids[k];
        const char *name = sdl.NameForId(ids[k]);
        snprintf(d->name, sizeof d->name, "%s", name ? name : "Controller");
        sdl.GuidToString(sdl.GuidForId(ids[k]), d->guid, sizeof d->guid);
        int type = sdl.TypeForId(ids[k]);
        if (sdl.IsGamepad(ids[k]) && type != SDL_JOYSTICK_TYPE_WHEEL) {
            d->pad = sdl.OpenPad(ids[k]);
        } else {
            d->stick = sdl.OpenStick(ids[k]);
            d->wheel = type == SDL_JOYSTICK_TYPE_WHEEL;
        }
        if (d->pad || d->stick)
            g_device_count++;
    }
    if (ids) sdl.Free(ids);
    int used[MAX_DEVICES] = {0}, player = 0;
    for (int p = 0; p < PORT_INPUT_PADS; p++) g_players[p] = -1;
    if (_stricmp(g_controller, "auto"))
        for (int i = 0; i < g_device_count; i++)
            if (!_stricmp(g_devices[i].guid, g_controller)) { g_players[player++] = i; used[i] = 1; break; }
    for (int i = 0; i < g_device_count && player < PORT_INPUT_PADS; i++)
        if (!used[i]) g_players[player++] = i;
}

static void read_gamepad(Device *d, PortPad *p)
{
    static const struct { int sdl; uint32_t bit; } map[] = {
        {SDL_PAD_SOUTH, PORT_BTN_A}, {SDL_PAD_EAST, PORT_BTN_B}, {SDL_PAD_WEST, PORT_BTN_X}, {SDL_PAD_NORTH, PORT_BTN_Y},
        {SDL_PAD_LEFT_SHOULDER, PORT_BTN_LB}, {SDL_PAD_RIGHT_SHOULDER, PORT_BTN_RB}, {SDL_PAD_BACK, PORT_BTN_BACK},
        {SDL_PAD_START, PORT_BTN_START}, {SDL_PAD_LEFT_STICK, PORT_BTN_LS}, {SDL_PAD_RIGHT_STICK, PORT_BTN_RS},
        {SDL_PAD_DPAD_UP, PORT_BTN_UP}, {SDL_PAD_DPAD_DOWN, PORT_BTN_DOWN}, {SDL_PAD_DPAD_LEFT, PORT_BTN_LEFT},
        {SDL_PAD_DPAD_RIGHT, PORT_BTN_RIGHT}, {SDL_PAD_GUIDE, PORT_BTN_GUIDE}};
    for (size_t i = 0; i < sizeof map / sizeof map[0]; i++)
        if (sdl.PadButton(d->pad, map[i].sdl)) p->buttons |= map[i].bit;
    p->lx = sdl.PadAxis(d->pad, 0) / 32767.0f;
    p->ly = sdl.PadAxis(d->pad, 1) / 32767.0f;
    p->rx = sdl.PadAxis(d->pad, 2) / 32767.0f;
    p->ry = sdl.PadAxis(d->pad, 3) / 32767.0f;
    p->lt = sdl.PadAxis(d->pad, 4) / 32767.0f;
    p->rt = sdl.PadAxis(d->pad, 5) / 32767.0f;
}

/* A raw joystick: a wheel (steering, throttle, brake from the configured axes) or an unknown pad (axes 0/1 the left
 * stick, 2/3 the right, the hat the d-pad); its buttons by wheel_buttons. */
static void read_joystick(Device *d, PortPad *p)
{
    int axes = sdl.StickAxes(d->stick), buttons = sdl.StickButtons(d->stick);
    const WheelSet *w = d->wheel ? wheel_for(d->guid, 0) : NULL;
    const uint32_t *words = w && w->has_buttons ? w->buttons : g_wheel_buttons;
    for (int b = 0; b < buttons && b < 32; b++)
        if (sdl.StickButton(d->stick, b)) p->buttons |= words[b];
    if (sdl.StickHats(d->stick) > 0) {
        uint8_t hat = sdl.StickHat(d->stick, 0);
        if (hat & SDL_HAT_UP) p->buttons |= PORT_BTN_UP;
        if (hat & SDL_HAT_DOWN) p->buttons |= PORT_BTN_DOWN;
        if (hat & SDL_HAT_LEFT) p->buttons |= PORT_BTN_LEFT;
        if (hat & SDL_HAT_RIGHT) p->buttons |= PORT_BTN_RIGHT;
    }
    if (d->wheel) {
        int axis_of[3], at_min = w && w->pedals_full_at_min >= 0 ? w->pedals_full_at_min : g_pedals_full_at_min;
        for (int k = 0; k < 3; k++) axis_of[k] = w && w->axes[k] >= 0 ? w->axes[k] : g_wheel_axes[k];
        float steer = axis_of[0] < axes ? sdl.StickAxis(d->stick, axis_of[0]) / 32767.0f : 0.0f;
        p->lx = port_input_shape_wheel(steer,
                                       w && w->deadzone >= 0 ? w->deadzone : g_set.wheel_deadzone,
                                       w && w->sensitivity >= 0 ? w->sensitivity : g_set.wheel_sensitivity,
                                       w && w->linearity >= 0 ? w->linearity : g_wheel_linearity);
        for (int k = 0; k < 2; k++) {
            int axis = axis_of[1 + k];
            float raw = axis < axes ? sdl.StickAxis(d->stick, axis) / 32767.0f : (at_min ? 1.0f : -1.0f);
            float pedal = at_min ? (1.0f - raw) * 0.5f : (raw + 1.0f) * 0.5f;
            pedal = pedal < 0.0f ? 0.0f : pedal > 1.0f ? 1.0f : pedal;
            if (k == 0) p->rt = pedal; else p->lt = pedal;
        }
        return;
    }
    if (axes > 0) p->lx = sdl.StickAxis(d->stick, 0) / 32767.0f;
    if (axes > 1) p->ly = sdl.StickAxis(d->stick, 1) / 32767.0f;
    if (axes > 2) p->rx = sdl.StickAxis(d->stick, 2) / 32767.0f;
    if (axes > 3) p->ry = sdl.StickAxis(d->stick, 3) / 32767.0f;
}

/* A rumble lasts a set time in SDL: renewed while it should run, so a lost controller cannot leave a motor on. */
static void apply_rumble(DWORD now)
{
    for (int p = 0; p < PORT_INPUT_PADS; p++) {
        int i = g_players[p];
        uint32_t wanted = g_set.vibration ? (uint32_t)g_rumble[p] : 0u;
        if (i < 0) { g_rumble_sent[p] = 0; continue; }
        if (wanted == g_rumble_sent[p] && (wanted == 0 || (LONG)(now - g_rumble_renew[p]) < 0))
            continue;
        uint16_t lo = (uint16_t)(wanted >> 16), hi = (uint16_t)wanted;
        if (g_devices[i].pad) sdl.RumblePad(g_devices[i].pad, lo, hi, 1000);
        else if (g_devices[i].stick) sdl.RumbleStick(g_devices[i].stick, lo, hi, 1000);
        g_rumble_sent[p] = wanted;
        g_rumble_renew[p] = now + 500;
    }
}
#endif

/* ---------------------------------------------------------------- API */

int port_input_start(const char *exe_dir, const char *game_dir)
{
    char path[1024];
    set_wheel_buttons("a,b,x,y,lb,rb,back,start,ls,rs");
    const char *appdata = getenv("APPDATA");
    if (appdata) {
        snprintf(path, sizeof path, "%s\\port-launcher\\input.ini", appdata);
        read_settings(path);
    }
    if (!game_dir)
        game_dir = getenv("PORT_INPUT_GAME_DIR");   /* set by the recompilers' play steps */
    if (game_dir && *game_dir) {
        snprintf(path, sizeof path, "%s\\input.ini", game_dir);
        read_settings(path);
    }
#if defined(_WIN32)
    if (!g_running) {
        g_running = load_sdl(exe_dir);
        for (int p = 0; p < PORT_INPUT_PADS; p++) g_players[p] = -1;
        if (g_running) scan();
        fprintf(stderr, "[input] %s; %d controller(s)\n", g_running ? "SDL3: every controller SDL knows" :
                "SDL3.dll not found: the runtime's own input", g_running ? g_device_count : 0);
    }
    return g_running;
#else
    (void)exe_dir;
    return 0;
#endif
}

void port_input_update(void)
{
#if defined(_WIN32)
    if (!g_running)
        return;
    sdl.UpdateGamepads();
    sdl.UpdateJoysticks();
    sdl.FlushEvents(0u, 0xFFFFFFFFu);   /* nothing here reads SDL's event queue */
    DWORD now = GetTickCount();
    if ((LONG)(now - g_scan_at) >= 0) {
        g_scan_at = now + 500;
        scan();
    }
    for (int p = 0; p < PORT_INPUT_PADS; p++) {
        PortPad *pad = &g_pads[p];
        int i = g_players[p];
        memset(pad, 0, sizeof *pad);
        if (i < 0)
            continue;
        Device *d = &g_devices[i];
        pad->connected = 1;
        pad->wheel = d->wheel;
        snprintf(pad->name, sizeof pad->name, "%s", d->name);
        snprintf(pad->guid, sizeof pad->guid, "%s", d->guid);
        if (d->pad) read_gamepad(d, pad); else read_joystick(d, pad);
        if (!pad->wheel) {
            shape_stick(&pad->lx, &pad->ly, g_set.stick_deadzone, g_set.stick_sensitivity);
            shape_stick(&pad->rx, &pad->ry, g_set.stick_deadzone, g_set.stick_sensitivity);
        }
        pad->lt = shape_trigger(pad->lt);
        pad->rt = shape_trigger(pad->rt);
        if (pad->lt > 0.25f) pad->buttons |= PORT_BTN_LT;
        if (pad->rt > 0.25f) pad->buttons |= PORT_BTN_RT;
    }
    apply_rumble(now);
#endif
}

void port_input_pad(int index, PortPad *out)
{
#if defined(_WIN32)
    if (index >= 0 && index < PORT_INPUT_PADS && g_running) {
        *out = g_pads[index];
        return;
    }
#endif
    memset(out, 0, sizeof *out);
}

void port_input_rumble(int index, float low, float high)
{
#if defined(_WIN32)
    if (index < 0 || index >= PORT_INPUT_PADS)
        return;
    float k = g_set.vibration_strength / 100.0f;
    float l = low * k, h = high * k;
    uint32_t lo = (uint32_t)((l < 0 ? 0 : l > 1 ? 1 : l) * 65535.0f), hi = (uint32_t)((h < 0 ? 0 : h > 1 ? 1 : h) * 65535.0f);
    InterlockedExchange(&g_rumble[index], (LONG)(lo << 16 | hi));
#else
    (void)index; (void)low; (void)high;
#endif
}

int port_input_count(void)
{
#if defined(_WIN32)
    return g_running ? g_device_count : 0;
#else
    return 0;
#endif
}

const char *port_input_device_name(int i)
{
#if defined(_WIN32)
    return g_running && i >= 0 && i < g_device_count ? g_devices[i].name : "";
#else
    (void)i;
    return "";
#endif
}

const char *port_input_device_guid(int i)
{
#if defined(_WIN32)
    return g_running && i >= 0 && i < g_device_count ? g_devices[i].guid : "";
#else
    (void)i;
    return "";
#endif
}

/* ---------------------------------------------------------------- audio devices */

static char g_audio_name[2][256];

#if defined(_WIN32)
/* The launcher writes input.ini with WritePrivateProfileStringW: read it the same way, then as UTF-8. */
static void read_ini_key(const char *path, const char *section, const char *key, char *out, size_t size)
{
    wchar_t wpath[1024], wsection[32], wkey[32], value[256];
    if (!MultiByteToWideChar(CP_UTF8, 0, path, -1, wpath, 1024) || !MultiByteToWideChar(CP_UTF8, 0, key, -1, wkey, 32) ||
        !MultiByteToWideChar(CP_UTF8, 0, section, -1, wsection, 32))
        return;
    if (GetPrivateProfileStringW(wsection, wkey, L"", value, 256, wpath) > 0)
        WideCharToMultiByte(CP_UTF8, 0, value, -1, out, (int)size, NULL, NULL);
}
#else
static void read_ini_key(const char *path, const char *section, const char *key, char *out, size_t size)
{
    FILE *f = fopen(path, "r");
    char line[1024], head[40];
    int in_section = 0;
    if (!f)
        return;
    snprintf(head, sizeof head, "[%s]", section);
    while (fgets(line, sizeof line, f)) {
        char *s = trim(line), *eq;
        if (*s == '[') { in_section = !_strnicmp(s, head, strlen(head)); continue; }
        if (!in_section || !(eq = strchr(s, '=')))
            continue;
        *eq = 0;
        if (!_stricmp(trim(s), key) && *trim(eq + 1))
            snprintf(out, size, "%s", trim(eq + 1));
    }
    fclose(f);
}
#endif

/* The launcher's settings folder: PORT_LAUNCHER_HOME, else %APPDATA% / ~/Library/Application Support / ~/.config. */
static int launcher_dir(char *out, size_t size)
{
    const char *home = getenv("PORT_LAUNCHER_HOME");
    if (home && *home) { snprintf(out, size, "%s", home); return 1; }
#if defined(_WIN32)
    wchar_t w[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"APPDATA", w, MAX_PATH);
    if (!n || n >= MAX_PATH || !WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)size, NULL, NULL))
        return 0;
    strncat(out, "\\port-launcher", size - strlen(out) - 1);
    return 1;
#elif defined(__APPLE__)
    const char *h = getenv("HOME");
    if (!h) return 0;
    snprintf(out, size, "%s/Library/Application Support/port-launcher", h);
    return 1;
#else
    const char *x = getenv("XDG_CONFIG_HOME"), *h = getenv("HOME");
    if (x && *x) snprintf(out, size, "%s/port-launcher", x);
    else if (h) snprintf(out, size, "%s/.config/port-launcher", h);
    else return 0;
    return 1;
#endif
}

/* [section] key from the launcher's input.ini, then the game's over it; out is left as it is when neither has it. */
static void read_setting(const char *game_dir, const char *section, const char *key, char *out, size_t size)
{
    char dir[1024], path[1100];
#if defined(_WIN32)
    const char sep = '\\';
#else
    const char sep = '/';
#endif
    if (launcher_dir(dir, sizeof dir)) {
        snprintf(path, sizeof path, "%s%cinput.ini", dir, sep);
        read_ini_key(path, section, key, out, size);
    }
    if (!game_dir)
        game_dir = getenv("PORT_INPUT_GAME_DIR");
    if (game_dir && *game_dir) {
        snprintf(path, sizeof path, "%s%cinput.ini", game_dir, sep);
        read_ini_key(path, section, key, out, size);
    }
}

static const char *audio_name(const char *game_dir, int input)
{
    char *out = g_audio_name[input ? 1 : 0];
    out[0] = 0;
    read_setting(game_dir, "audio", input ? "input" : "output", out, sizeof g_audio_name[0]);
    return out;
}

const char *port_input_audio_output(const char *game_dir) { return audio_name(game_dir, 0); }
const char *port_input_audio_input(const char *game_dir) { return audio_name(game_dir, 1); }

int port_input_audio_is(const char *chosen, const char *name)
{
    size_t n;
    if (!chosen || !*chosen || !name || !*name)
        return 0;
    n = strlen(name);
    if (!_stricmp(chosen, name))
        return 1;
    /* a cut name (31 characters and more) matches the start of the chosen one */
    return n >= 24 && strlen(chosen) > n && !_strnicmp(chosen, name, n);
}

#if defined(_WIN32)
typedef struct { WORD wMid, wPid; UINT vDriverVersion; WCHAR szPname[32]; DWORD dwFormats; WORD wChannels, wReserved1; DWORD dwSupport; } PiWaveOutCaps;

unsigned port_input_waveout_device(const char *game_dir)
{
    const char *chosen = port_input_audio_output(game_dir);
    HMODULE winmm;
    UINT (WINAPI *count)(void);
    UINT (WINAPI *caps)(UINT_PTR, PiWaveOutCaps *, UINT);
    if (!*chosen || !(winmm = LoadLibraryA("winmm.dll")))
        return (unsigned)-1;   /* WAVE_MAPPER */
    *(FARPROC *)&count = GetProcAddress(winmm, "waveOutGetNumDevs");
    *(FARPROC *)&caps = GetProcAddress(winmm, "waveOutGetDevCapsW");
    if (count && caps) {
        UINT n = count();
        for (UINT i = 0; i < n; i++) {
            PiWaveOutCaps c;
            char name[128];
            if (caps(i, &c, sizeof c) == 0 && WideCharToMultiByte(CP_UTF8, 0, c.szPname, -1, name, sizeof name, NULL, NULL) &&
                port_input_audio_is(chosen, name))
                return i;
        }
    }
    return (unsigned)-1;
}

/* The MMDevice API through its vtables (no SDK headers or import libraries needed). */
typedef struct PiUnknown { struct PiUnknownVtbl *v; } PiUnknown;
typedef struct PiUnknownVtbl {
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(void *, const GUID *, void **);
    ULONG (STDMETHODCALLTYPE *AddRef)(void *);
    ULONG (STDMETHODCALLTYPE *Release)(void *);
    void *m[8];
} PiUnknownVtbl;
typedef struct { GUID fmtid; DWORD pid; } PiPropKey;
typedef struct { WORD vt, r1, r2, r3; union { LPWSTR pwszVal; ULONGLONG pad[2]; } u; } PiPropVariant;
typedef HRESULT (STDMETHODCALLTYPE *PiEnumFn)(void *, int, DWORD, void **);
typedef HRESULT (STDMETHODCALLTYPE *PiCountFn)(void *, UINT *);
typedef HRESULT (STDMETHODCALLTYPE *PiItemFn)(void *, UINT, void **);
typedef HRESULT (STDMETHODCALLTYPE *PiOpenStoreFn)(void *, DWORD, void **);
typedef HRESULT (STDMETHODCALLTYPE *PiGetIdFn)(void *, LPWSTR *);
typedef HRESULT (STDMETHODCALLTYPE *PiGetValueFn)(void *, const PiPropKey *, PiPropVariant *);

static wchar_t g_endpoint[2][256];

const wchar_t *port_input_audio_endpoint(const char *game_dir, int input)
{
    static const GUID clsid_enum = {0xBCDE0395, 0xE52F, 0x467C, {0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E}};
    static const GUID iid_enum = {0xA95664D2, 0x9614, 0x4F35, {0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6}};
    static const PiPropKey friendly = {{0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14};
    const char *chosen = audio_name(game_dir, input);
    wchar_t *out = g_endpoint[input ? 1 : 0];
    const wchar_t *found = NULL;
    HMODULE ole;
    HRESULT (WINAPI *init)(void *, DWORD);
    HRESULT (WINAPI *create)(const GUID *, void *, DWORD, const GUID *, void **);
    void (WINAPI *uninit)(void);
    void (WINAPI *freeMem)(void *);
    PiUnknown *en = NULL, *coll = NULL;
    out[0] = 0;
    if (!*chosen || !(ole = LoadLibraryA("ole32.dll")))
        return NULL;
    *(FARPROC *)&init = GetProcAddress(ole, "CoInitializeEx");
    *(FARPROC *)&create = GetProcAddress(ole, "CoCreateInstance");
    *(FARPROC *)&uninit = GetProcAddress(ole, "CoUninitialize");
    *(FARPROC *)&freeMem = GetProcAddress(ole, "CoTaskMemFree");
    if (!init || !create || !uninit || !freeMem)
        return NULL;
    HRESULT hr_init = init(NULL, 0x2 /* COINIT_APARTMENTTHREADED */);
    if (create(&clsid_enum, NULL, 0x17 /* CLSCTX_ALL */, &iid_enum, (void **)&en) == 0 && en) {
        /* IMMDeviceEnumerator::EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, &collection) */
        PiEnumFn enumerate = (PiEnumFn)en->v->m[0];
        if (enumerate(en, input ? 1 : 0, 1, (void **)&coll) == 0 && coll) {
            PiCountFn getCount = (PiCountFn)coll->v->m[0];
            PiItemFn item = (PiItemFn)coll->v->m[1];
            UINT n = 0;
            getCount(coll, &n);
            for (UINT i = 0; i < n && !found; i++) {
                PiUnknown *dev = NULL, *store = NULL;
                if (item(coll, i, (void **)&dev) != 0 || !dev)
                    continue;
                /* IMMDevice: Activate, OpenPropertyStore, GetId, GetState */
                PiOpenStoreFn openStore = (PiOpenStoreFn)dev->v->m[1];
                PiGetIdFn getId = (PiGetIdFn)dev->v->m[2];
                if (openStore(dev, 0 /* STGM_READ */, (void **)&store) == 0 && store) {
                    /* IPropertyStore: GetCount, GetAt, GetValue */
                    PiGetValueFn getValue = (PiGetValueFn)store->v->m[2];
                    PiPropVariant pv;
                    char name[256];
                    memset(&pv, 0, sizeof pv);
                    if (getValue(store, &friendly, &pv) == 0 && pv.vt == 31 /* VT_LPWSTR */ && pv.u.pwszVal &&
                        WideCharToMultiByte(CP_UTF8, 0, pv.u.pwszVal, -1, name, sizeof name, NULL, NULL) && port_input_audio_is(chosen, name)) {
                        LPWSTR id = NULL;
                        if (getId(dev, &id) == 0 && id) {
                            wcsncpy(out, id, 255);
                            out[255] = 0;
                            freeMem(id);
                            found = out;
                        }
                    }
                    if (pv.vt == 31 && pv.u.pwszVal) freeMem(pv.u.pwszVal);
                    store->v->Release(store);
                }
                dev->v->Release(dev);
            }
            coll->v->Release(coll);
        }
        en->v->Release(en);
    }
    if (hr_init == 0 || hr_init == 1)
        uninit();
    return found;
}
#endif

/* ---------------------------------------------------------------- audio interfaces (ASIO)
 * The way rs_asio (github.com/mdias/rs_asio) gives Rocksmith a USB audio interface: the interface's ASIO driver,
 * opened by its CLSID from HKLM\SOFTWARE\ASIO, one channel of it per instrument or microphone, and a pair of its
 * outputs for the game's sound. The IASIO interface is declared here from its documented layout (no ASIO SDK). The
 * driver runs on a thread of its own (its COM apartment); its buffer switches move samples through lock-free rings:
 * one per input, read by the game at its own rate, and one for the output, written by the game. */

#if defined(_WIN32)
typedef long AsioErr;          /* ASIO's long: 32 bits on Windows, both widths */
#define ASE_OK 0

#if defined(_M_IX86) || defined(__i386__)
/* IASIO's methods are thiscall on 32-bit Windows: __fastcall with an unused second register argument is that call */
#define ASIO_CC __fastcall
#define ASIO_THIS void *self, void *edx_
#define ASIO_ME(p) (p), NULL
#else
#define ASIO_CC
#define ASIO_THIS void *self
#define ASIO_ME(p) (p)
#endif

typedef struct { long channel, isInput, isActive, channelGroup, type; char name[32]; } AsioChannelInfo;
typedef struct { long isInput, channelNum; void *buffers[2]; } AsioBufferInfo;
typedef struct {
    void (*bufferSwitch)(long index, long direct);
    void (*sampleRateDidChange)(double rate);
    long (*asioMessage)(long selector, long value, void *message, double *opt);
    void *(*bufferSwitchTimeInfo)(void *time, long index, long direct);
} AsioCallbacks;

typedef struct AsioVtbl {
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(void *, const GUID *, void **);
    ULONG (STDMETHODCALLTYPE *AddRef)(void *);
    ULONG (STDMETHODCALLTYPE *Release)(void *);
    long (ASIO_CC *init)(ASIO_THIS, void *sys);
    void (ASIO_CC *getDriverName)(ASIO_THIS, char *name);
    long (ASIO_CC *getDriverVersion)(ASIO_THIS);
    void (ASIO_CC *getErrorMessage)(ASIO_THIS, char *text);
    AsioErr (ASIO_CC *start)(ASIO_THIS);
    AsioErr (ASIO_CC *stop)(ASIO_THIS);
    AsioErr (ASIO_CC *getChannels)(ASIO_THIS, long *ins, long *outs);
    AsioErr (ASIO_CC *getLatencies)(ASIO_THIS, long *in, long *out);
    AsioErr (ASIO_CC *getBufferSize)(ASIO_THIS, long *min, long *max, long *preferred, long *granularity);
    AsioErr (ASIO_CC *canSampleRate)(ASIO_THIS, double rate);
    AsioErr (ASIO_CC *getSampleRate)(ASIO_THIS, double *rate);
    AsioErr (ASIO_CC *setSampleRate)(ASIO_THIS, double rate);
    AsioErr (ASIO_CC *getClockSources)(ASIO_THIS, void *clocks, long *count);
    AsioErr (ASIO_CC *setClockSource)(ASIO_THIS, long ref);
    AsioErr (ASIO_CC *getSamplePosition)(ASIO_THIS, void *pos, void *stamp);
    AsioErr (ASIO_CC *getChannelInfo)(ASIO_THIS, AsioChannelInfo *info);
    AsioErr (ASIO_CC *createBuffers)(ASIO_THIS, AsioBufferInfo *infos, long count, long size, AsioCallbacks *callbacks);
    AsioErr (ASIO_CC *disposeBuffers)(ASIO_THIS);
    AsioErr (ASIO_CC *controlPanel)(ASIO_THIS);
    AsioErr (ASIO_CC *future)(ASIO_THIS, long selector, void *opt);
    AsioErr (ASIO_CC *outputReady)(ASIO_THIS);
} AsioVtbl;
typedef struct { AsioVtbl *v; } Asio;

/* ASIO's sample types (the little-endian ones; the big-endian ones are for Macs) */
enum { AST_INT16 = 16, AST_INT24 = 17, AST_INT32 = 18, AST_FLOAT32 = 19, AST_FLOAT64 = 20,
       AST_INT32_16 = 24, AST_INT32_18 = 25, AST_INT32_20 = 26, AST_INT32_24 = 27 };

/* ---- the drivers installed */

typedef struct { char name[128]; CLSID clsid; } AsioDriver;
#define MAX_ASIO_DRIVERS 32
static AsioDriver g_asio_drivers[MAX_ASIO_DRIVERS];
static int g_asio_driver_count = -1;

#if defined(PORT_INPUT_TESTING)
/* tests: an IASIO object of their own for a driver name (NULL: the installed drivers) */
void *(*port_input_asio_test_driver)(const char *name);
#endif

static void asio_list_drivers(void)
{
    HMODULE adv = LoadLibraryA("advapi32.dll"), ole = LoadLibraryA("ole32.dll");
    LONG (WINAPI *open)(HKEY, LPCWSTR, DWORD, REGSAM, HKEY *);
    LONG (WINAPI *enumKey)(HKEY, DWORD, LPWSTR, LPDWORD, LPDWORD, LPWSTR, LPDWORD, PFILETIME);
    LONG (WINAPI *getValue)(HKEY, LPCWSTR, LPCWSTR, DWORD, LPDWORD, PVOID, LPDWORD);
    LONG (WINAPI *close)(HKEY);
    HRESULT (WINAPI *clsidFrom)(LPCOLESTR, LPCLSID);
    HKEY root;
    g_asio_driver_count = 0;
    if (!adv || !ole)
        return;
    *(FARPROC *)&open = GetProcAddress(adv, "RegOpenKeyExW");
    *(FARPROC *)&enumKey = GetProcAddress(adv, "RegEnumKeyExW");
    *(FARPROC *)&getValue = GetProcAddress(adv, "RegGetValueW");
    *(FARPROC *)&close = GetProcAddress(adv, "RegCloseKey");
    *(FARPROC *)&clsidFrom = GetProcAddress(ole, "CLSIDFromString");
    /* this process's own registry view: a 32-bit game finds the 32-bit drivers, a 64-bit one the 64-bit drivers */
    if (!open || !enumKey || !getValue || !close || !clsidFrom ||
        open(HKEY_LOCAL_MACHINE, L"SOFTWARE\\ASIO", 0, KEY_READ, &root) != ERROR_SUCCESS)
        return;
    for (DWORD i = 0; g_asio_driver_count < MAX_ASIO_DRIVERS; i++) {
        wchar_t name[128], clsid[64];
        DWORD n = 128, size = sizeof clsid;
        if (enumKey(root, i, name, &n, NULL, NULL, NULL, NULL) != ERROR_SUCCESS)
            break;
        AsioDriver *d = &g_asio_drivers[g_asio_driver_count];
        if (getValue(root, name, L"CLSID", 0x2 /* RRF_RT_REG_SZ */, NULL, clsid, &size) == ERROR_SUCCESS &&
            clsidFrom(clsid, &d->clsid) == 0 &&
            WideCharToMultiByte(CP_UTF8, 0, name, -1, d->name, sizeof d->name, NULL, NULL))
            g_asio_driver_count++;
    }
    close(root);
}

/* ---- rings: one writer thread, one reader thread */

typedef struct {
    float *data;
    uint32_t size;               /* a power of two (samples) */
    volatile LONG w, r;          /* samples written / read, wrapping */
} AsioRing;

static void ring_init(AsioRing *q, uint32_t size)
{
    q->data = (float *)calloc(size, sizeof(float));
    q->size = q->data ? size : 0;
    q->w = q->r = 0;
}

static uint32_t ring_count(const AsioRing *q) { return (uint32_t)q->w - (uint32_t)q->r; }

static void ring_push(AsioRing *q, float v)
{
    uint32_t w = (uint32_t)q->w;
    if (!q->size || w - (uint32_t)q->r >= q->size)
        return;                  /* full: the newest is dropped */
    q->data[w & (q->size - 1)] = v;
    MemoryBarrier();
    q->w = (LONG)(w + 1);
}

static int ring_pop(AsioRing *q, float *v)
{
    uint32_t r = (uint32_t)q->r;
    if (!q->size || (uint32_t)q->w == r)
        return 0;
    MemoryBarrier();
    *v = q->data[r & (q->size - 1)];
    MemoryBarrier();
    q->r = (LONG)(r + 1);
    return 1;
}

/* A linear resampler between the interface's rate and the game's. */
typedef struct { double pos; float prev[2], next[2]; int primed; } AsioResampler;

/* ---- the running driver */

#define ASIO_INPUTS 3            /* PORT_ASIO_INSTRUMENT1, PORT_ASIO_INSTRUMENT2, PORT_ASIO_MIC */
static struct {
    int wanted;
    volatile LONG running;
    char driver[128];
    int channel[ASIO_INPUTS];    /* 1-based input channels, 0 = none */
    int output, out_channel;     /* the game's sound to outputs out_channel and out_channel + 1 (1-based) */
    int ask_buffer, ask_rate;
    /* set on the driver thread */
    Asio *asio;
    long ins, outs, buffer, out_ready;
    int rate;
    AsioBufferInfo infos[ASIO_INPUTS + 2];
    long types[ASIO_INPUTS + 2];
    int slot_of[ASIO_INPUTS + 2];   /* the source (0..2) or the output side (3 left, 4 right) of each buffer */
    int buffer_count;
    char in_names[ASIO_INPUTS][32];
    AsioRing in[ASIO_INPUTS], out;   /* out: interleaved stereo */
    AsioResampler in_rs[ASIO_INPUTS], out_rs;
    volatile LONG reset;
    volatile LONG64 played;          /* game frames the interface has played (at its rate) */
    void (*pull)(int16_t *stereo, int frames, void *user);   /* port_input_asio_pull_s16 */
    void *pull_user;
    int pull_rate;
    HANDLE thread, stop_event, ready_event;
    char error[192];
} g_asio;

static float sample_in(const void *buf, long type, long i)
{
    const uint8_t *b = (const uint8_t *)buf;
    switch (type) {
    case AST_INT16: return ((const int16_t *)b)[i] / 32768.0f;
    case AST_INT24: {
        const uint8_t *p = b + i * 3;
        int32_t v = (int32_t)((uint32_t)p[0] << 8 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 24);
        return v / 2147483648.0f;
    }
    case AST_INT32: return ((const int32_t *)b)[i] / 2147483648.0f;
    case AST_FLOAT32: return ((const float *)b)[i];
    case AST_FLOAT64: return (float)((const double *)b)[i];
    case AST_INT32_16: return ((const int32_t *)b)[i] / 32768.0f;
    case AST_INT32_18: return ((const int32_t *)b)[i] / 131072.0f;
    case AST_INT32_20: return ((const int32_t *)b)[i] / 524288.0f;
    case AST_INT32_24: return ((const int32_t *)b)[i] / 8388608.0f;
    default: return 0.0f;
    }
}

static void sample_out(void *buf, long type, long i, float v)
{
    uint8_t *b = (uint8_t *)buf;
    double d = v < -1.0f ? -1.0 : v > 1.0f ? 1.0 : v;
    switch (type) {
    case AST_INT16: ((int16_t *)b)[i] = (int16_t)(d * 32767.0); break;
    case AST_INT24: {
        int32_t x = (int32_t)(d * 8388607.0);
        uint8_t *p = b + i * 3;
        p[0] = (uint8_t)x; p[1] = (uint8_t)(x >> 8); p[2] = (uint8_t)(x >> 16);
        break;
    }
    case AST_INT32: ((int32_t *)b)[i] = (int32_t)(d * 2147483647.0); break;
    case AST_FLOAT32: ((float *)b)[i] = (float)d; break;
    case AST_FLOAT64: ((double *)b)[i] = d; break;
    case AST_INT32_16: ((int32_t *)b)[i] = (int32_t)(d * 32767.0); break;
    case AST_INT32_18: ((int32_t *)b)[i] = (int32_t)(d * 131071.0); break;
    case AST_INT32_20: ((int32_t *)b)[i] = (int32_t)(d * 524287.0); break;
    case AST_INT32_24: ((int32_t *)b)[i] = (int32_t)(d * 8388607.0); break;
    default: break;
    }
}

static int sample_type_known(long t) { return (t >= AST_INT16 && t <= AST_FLOAT64) || (t >= AST_INT32_16 && t <= AST_INT32_24); }

/* The driver's thread, once per buffer: the inputs into their rings, the game's sound out of its ring. */
static void asio_buffer_switch(long index, long direct)
{
    long n = g_asio.buffer, played = 0;
    void *left = NULL, *right = NULL;
    long ltype = 0, rtype = 0;
    (void)direct;
    for (int k = 0; k < g_asio.buffer_count; k++) {
        int slot = g_asio.slot_of[k];
        void *buf = g_asio.infos[k].buffers[index];
        if (slot < ASIO_INPUTS)
            for (long i = 0; i < n; i++) ring_push(&g_asio.in[slot], sample_in(buf, g_asio.types[k], i));
        else if (slot == ASIO_INPUTS) { left = buf; ltype = g_asio.types[k]; }
        else { right = buf; rtype = g_asio.types[k]; }
    }
    if ((left || right) && g_asio.pull) {
        /* the game's sound asked for here, a buffer ahead at most */
        static int16_t pcm[8192 * 2];
        int want = (int)((double)n * g_asio.pull_rate / g_asio.rate) + 2;
        if (want > 8192) want = 8192;
        while (ring_count(&g_asio.out) / 2 < (uint32_t)n) {
            g_asio.pull(pcm, want, g_asio.pull_user);
            if (port_input_asio_write_s16(pcm, want, 2, g_asio.pull_rate) < want) break;
        }
    }
    if (left || right) {
        for (long i = 0; i < n; i++) {
            float l = 0.0f, r = 0.0f;
            if (ring_count(&g_asio.out) >= 2) { ring_pop(&g_asio.out, &l); ring_pop(&g_asio.out, &r); played++; }
            if (left) sample_out(left, ltype, i, l);
            if (right) sample_out(right, rtype, i, r);
        }
        if (played) InterlockedExchangeAdd64(&g_asio.played, played);
    }
    if (g_asio.out_ready)
        g_asio.asio->v->outputReady(ASIO_ME(g_asio.asio));
}

static void *asio_buffer_switch_time(void *time, long index, long direct)
{
    asio_buffer_switch(index, direct);
    return time;
}

static void asio_reopen_later(void)
{
    InterlockedExchange(&g_asio.reset, 1);
    SetEvent(g_asio.stop_event);
}

static void asio_rate_changed(double rate) { (void)rate; asio_reopen_later(); }

static long asio_message(long selector, long value, void *message, double *opt)
{
    (void)message; (void)opt;
    switch (selector) {
    case 1: return value >= 2 && value <= 6;   /* kAsioSelectorSupported: the ones below */
    case 2: return 2;                          /* kAsioEngineVersion */
    case 3: case 4:                            /* kAsioResetRequest, kAsioBufferSizeChange: open it again */
        asio_reopen_later();
        return 1;
    case 5: case 6: return 1;                  /* kAsioResyncRequest, kAsioLatenciesChanged */
    default: return 0;                         /* no time info: bufferSwitch is called */
    }
}

static AsioCallbacks g_asio_callbacks = {asio_buffer_switch, asio_rate_changed, asio_message, asio_buffer_switch_time};

static void asio_close(void)
{
    if (!g_asio.asio) return;
    if (g_asio.buffer_count) {
        g_asio.asio->v->stop(ASIO_ME(g_asio.asio));
        g_asio.asio->v->disposeBuffers(ASIO_ME(g_asio.asio));
    }
    g_asio.asio->v->Release(g_asio.asio);
    g_asio.asio = NULL;
    g_asio.buffer_count = 0;
}

/* Opens the driver and starts it, on the driver thread. 1 when it runs; else g_asio.error says why. */
static int asio_open(void)
{
    HMODULE ole = LoadLibraryA("ole32.dll");
    HRESULT (WINAPI *create)(const GUID *, void *, DWORD, const GUID *, void **) = NULL;
    const AsioDriver *drv = NULL;
    Asio *a = NULL;
    if (ole) *(FARPROC *)&create = GetProcAddress(ole, "CoCreateInstance");
#if defined(PORT_INPUT_TESTING)
    if (port_input_asio_test_driver && (a = (Asio *)port_input_asio_test_driver(g_asio.driver)) != NULL)
        goto created;
#endif
    if (g_asio_driver_count < 0) asio_list_drivers();
    for (int i = 0; i < g_asio_driver_count && !drv; i++)
        if (!_stricmp(g_asio.driver, g_asio_drivers[i].name)) drv = &g_asio_drivers[i];
    if (!drv) { snprintf(g_asio.error, sizeof g_asio.error, "the ASIO driver is not installed"); return 0; }
    /* an ASIO driver is created with its CLSID as the interface id as well */
    if (!create || create(&drv->clsid, NULL, 1 /* CLSCTX_INPROC_SERVER */, &drv->clsid, (void **)&a) != 0 || !a) {
        snprintf(g_asio.error, sizeof g_asio.error, "the driver did not load");
        return 0;
    }
#if defined(PORT_INPUT_TESTING)
created:
#endif
    g_asio.asio = a;
    if (!a->v->init(ASIO_ME(a), GetDesktopWindow())) {
        char why[128] = "";
        a->v->getErrorMessage(ASIO_ME(a), why);
        snprintf(g_asio.error, sizeof g_asio.error, "the driver did not start (%s)", why);
        return 0;
    }
    g_asio.ins = g_asio.outs = 0;
    a->v->getChannels(ASIO_ME(a), &g_asio.ins, &g_asio.outs);
    if (g_asio.ask_rate > 0 && a->v->canSampleRate(ASIO_ME(a), g_asio.ask_rate) == ASE_OK)
        a->v->setSampleRate(ASIO_ME(a), g_asio.ask_rate);
    double rate = 0;
    a->v->getSampleRate(ASIO_ME(a), &rate);
    g_asio.rate = rate > 0 ? (int)(rate + 0.5) : 48000;
    long mn = 0, mx = 0, pref = 0, gran = 0;
    a->v->getBufferSize(ASIO_ME(a), &mn, &mx, &pref, &gran);
    long size = pref > 0 ? pref : 256;
    if (g_asio.ask_buffer > 0 && mn > 0 && mx >= mn) {
        size = g_asio.ask_buffer < mn ? mn : g_asio.ask_buffer > mx ? mx : g_asio.ask_buffer;
        if (gran == -1) { long p = mn; while (p < size && p * 2 <= mx) p *= 2; size = p; }   /* powers of two */
        else if (gran > 0) size = mn + (size - mn) / gran * gran;
        else size = pref > 0 ? pref : mn;                                                  /* one size only */
    }
    g_asio.buffer = size;
    /* the buffers: each chosen input, then the output pair */
    int n = 0;
    for (int s = 0; s < ASIO_INPUTS; s++) {
        int ch = g_asio.channel[s] - 1;
        g_asio.in_names[s][0] = 0;
        if (ch < 0 || ch >= g_asio.ins) continue;
        g_asio.infos[n].isInput = 1;
        g_asio.infos[n].channelNum = ch;
        g_asio.slot_of[n++] = s;
    }
    if (g_asio.output && g_asio.outs > 0) {
        int ch = g_asio.out_channel - 1;
        if (ch < 0 || ch >= g_asio.outs) ch = 0;
        for (int k = 0; k < 2 && ch + k < g_asio.outs; k++) {
            g_asio.infos[n].isInput = 0;
            g_asio.infos[n].channelNum = ch + k;
            g_asio.slot_of[n++] = ASIO_INPUTS + k;
        }
    }
    if (!n) { snprintf(g_asio.error, sizeof g_asio.error, "none of the chosen channels is on this interface"); return 0; }
    for (int k = 0; k < n; k++) {
        AsioChannelInfo info;
        memset(&info, 0, sizeof info);
        info.channel = g_asio.infos[k].channelNum;
        info.isInput = g_asio.infos[k].isInput;
        a->v->getChannelInfo(ASIO_ME(a), &info);
        g_asio.types[k] = info.type;
        if (!sample_type_known(info.type)) {
            snprintf(g_asio.error, sizeof g_asio.error, "channel %ld has sample type %ld, not supported", info.channel + 1, info.type);
            return 0;
        }
        if (g_asio.slot_of[k] < ASIO_INPUTS) {
            info.name[31] = 0;
            snprintf(g_asio.in_names[g_asio.slot_of[k]], 32, "%s", info.name);
        }
    }
    if (a->v->createBuffers(ASIO_ME(a), g_asio.infos, n, size, &g_asio_callbacks) != ASE_OK) {
        snprintf(g_asio.error, sizeof g_asio.error, "the driver did not make %ld-sample buffers", size);
        return 0;
    }
    g_asio.buffer_count = n;
    g_asio.out_ready = a->v->outputReady(ASIO_ME(a)) == ASE_OK;
    if (a->v->start(ASIO_ME(a)) != ASE_OK) {
        snprintf(g_asio.error, sizeof g_asio.error, "the driver did not start its buffers");
        return 0;
    }
    return 1;
}

static void asio_log(void)
{
    if (g_asio.running)
        fprintf(stderr, "[asio] %s: %d Hz, %ld-sample buffer (%.1f ms); inputs %d, %d, mic %d; game sound %s\n",
                g_asio.driver, g_asio.rate, g_asio.buffer, g_asio.buffer * 1000.0 / g_asio.rate, g_asio.channel[0],
                g_asio.channel[1], g_asio.channel[2], g_asio.output ? "to the interface" : "to the usual output");
    else
        fprintf(stderr, "[asio] %s: %s; the game keeps its usual sound\n", g_asio.driver,
                *g_asio.error ? g_asio.error : "did not start");
}

static DWORD WINAPI asio_thread(void *unused)
{
    HMODULE ole = LoadLibraryA("ole32.dll");
    HRESULT (WINAPI *init)(void *, DWORD) = NULL;
    void (WINAPI *uninit)(void) = NULL;
    (void)unused;
    if (ole) {
        *(FARPROC *)&init = GetProcAddress(ole, "CoInitializeEx");
        *(FARPROC *)&uninit = GetProcAddress(ole, "CoUninitialize");
    }
    HRESULT hr = init ? init(NULL, 0x2 /* COINIT_APARTMENTTHREADED */) : (HRESULT)-1;
    if (!asio_open()) asio_close(); else g_asio.running = 1;
    SetEvent(g_asio.ready_event);
    while (g_asio.running) {
        /* drivers that post window messages to their apartment need them pumped */
        DWORD w = MsgWaitForMultipleObjects(1, &g_asio.stop_event, FALSE, INFINITE, QS_ALLINPUT);
        if (w == WAIT_OBJECT_0 + 1) {
            MSG m;
            while (PeekMessageA(&m, NULL, 0, 0, PM_REMOVE)) { TranslateMessage(&m); DispatchMessageA(&m); }
            continue;
        }
        if (InterlockedExchange(&g_asio.reset, 0)) {
            fprintf(stderr, "[asio] the driver asked to be opened again\n");
            asio_close();
            g_asio.running = 0;
            if (!asio_open()) asio_close(); else g_asio.running = 1;
            asio_log();
            continue;
        }
        break;   /* port_input_asio_stop */
    }
    asio_close();
    g_asio.running = 0;
    if (uninit && (hr == 0 || hr == 1)) uninit();
    return 0;
}

/* One frame (channels values) at the reader's rate into out; 0 when the ring has run dry. */
static int resample_pull(AsioRing *q, AsioResampler *rs, int channels, double step, float *out)
{
    while (!rs->primed || rs->pos >= 1.0) {
        float v[2] = {0, 0};
        if (ring_count(q) < (uint32_t)channels) return 0;
        for (int c = 0; c < channels; c++) ring_pop(q, &v[c]);
        if (!rs->primed) {
            for (int c = 0; c < channels; c++) rs->prev[c] = rs->next[c] = v[c];
            rs->primed = 1;
            rs->pos = 0;
            continue;
        }
        for (int c = 0; c < channels; c++) { rs->prev[c] = rs->next[c]; rs->next[c] = v[c]; }
        rs->pos -= 1.0;
    }
    for (int c = 0; c < channels; c++) out[c] = rs->prev[c] + (rs->next[c] - rs->prev[c]) * (float)rs->pos;
    rs->pos += step;
    return 1;
}
#endif

int port_input_asio_start(const char *game_dir)
{
#if defined(_WIN32)
    static const char *keys[ASIO_INPUTS] = {"instrument1", "instrument2", "mic"};
    char v[64];
    if (g_asio.wanted)
        return g_asio.running;
    memset(&g_asio, 0, sizeof g_asio);
    g_asio.wanted = 1;
    read_setting(game_dir, "asio", "driver", g_asio.driver, sizeof g_asio.driver);
    if (!*g_asio.driver || !_stricmp(g_asio.driver, "none"))
        return 0;   /* no interface chosen ("none": not for this game): the game keeps its usual sound */
    g_asio.channel[0] = 1;
    g_asio.output = 1;
    g_asio.out_channel = 1;
    g_asio.ask_rate = 48000;
    for (int s = 0; s < ASIO_INPUTS; s++) {
        v[0] = 0;
        read_setting(game_dir, "asio", keys[s], v, sizeof v);
        if (*v) g_asio.channel[s] = clampi(atoi(v), 0, 64);
    }
    v[0] = 0; read_setting(game_dir, "asio", "output", v, sizeof v); if (*v) g_asio.output = atoi(v) != 0;
    v[0] = 0; read_setting(game_dir, "asio", "output_channel", v, sizeof v); if (*v) g_asio.out_channel = clampi(atoi(v), 1, 64);
    v[0] = 0; read_setting(game_dir, "asio", "buffer", v, sizeof v); if (*v) g_asio.ask_buffer = clampi(atoi(v), 0, 8192);
    v[0] = 0; read_setting(game_dir, "asio", "rate", v, sizeof v); if (*v) g_asio.ask_rate = clampi(atoi(v), 0, 192000);
    for (int s = 0; s < ASIO_INPUTS; s++) ring_init(&g_asio.in[s], 1u << 16);
    ring_init(&g_asio.out, 1u << 16);
    g_asio.stop_event = CreateEventA(NULL, FALSE, FALSE, NULL);
    g_asio.ready_event = CreateEventA(NULL, TRUE, FALSE, NULL);
    g_asio.thread = CreateThread(NULL, 0, asio_thread, NULL, 0, NULL);
    if (g_asio.thread) WaitForSingleObject(g_asio.ready_event, 10000);
    asio_log();
    return g_asio.running;
#else
    (void)game_dir;
    return 0;
#endif
}

void port_input_asio_stop(void)
{
#if defined(_WIN32)
    if (g_asio.thread) {
        SetEvent(g_asio.stop_event);
        WaitForSingleObject(g_asio.thread, 5000);
        CloseHandle(g_asio.thread);
    }
    if (g_asio.stop_event) CloseHandle(g_asio.stop_event);
    if (g_asio.ready_event) CloseHandle(g_asio.ready_event);
    for (int s = 0; s < ASIO_INPUTS; s++) free(g_asio.in[s].data);
    free(g_asio.out.data);
    memset(&g_asio, 0, sizeof g_asio);
#endif
}

int port_input_asio_rate(void)
{
#if defined(_WIN32)
    return g_asio.running ? g_asio.rate : 0;
#else
    return 0;
#endif
}

int port_input_asio_has(int source)
{
#if defined(_WIN32)
    if (!g_asio.running) return 0;
    if (source == PORT_ASIO_OUTPUT) return g_asio.output && g_asio.outs > 0;
    return source >= 0 && source < ASIO_INPUTS && g_asio.channel[source] > 0 && g_asio.channel[source] <= g_asio.ins;
#else
    (void)source;
    return 0;
#endif
}

const char *port_input_asio_channel_name(int source)
{
#if defined(_WIN32)
    return source >= 0 && source < ASIO_INPUTS ? g_asio.in_names[source] : "";
#else
    (void)source;
    return "";
#endif
}

int port_input_asio_read(int source, float *out, int frames, int rate)
{
#if defined(_WIN32)
    if (!port_input_asio_has(source) || frames <= 0 || !out)
        return 0;
    AsioRing *q = &g_asio.in[source];
    if (rate <= 0) rate = g_asio.rate;
    /* an instrument is heard as it is played: what has waited longer than a few buffers is dropped */
    uint32_t keep = (uint32_t)(g_asio.buffer * 4 + (long)((double)frames * g_asio.rate / rate) + 64);
    uint32_t have = ring_count(q);
    if (have > keep) { InterlockedExchangeAdd(&q->r, (LONG)(have - keep)); g_asio.in_rs[source].primed = 0; }
    double step = (double)g_asio.rate / rate;
    int got = 0;
    while (got < frames && resample_pull(q, &g_asio.in_rs[source], 1, step, &out[got])) got++;
    return got;
#else
    (void)source; (void)out; (void)frames; (void)rate;
    return 0;
#endif
}

int port_input_asio_write(const float *stereo, int frames, int rate)
{
#if defined(_WIN32)
    if (!port_input_asio_has(PORT_ASIO_OUTPUT) || frames <= 0 || !stereo)
        return 0;
    if (rate <= 0) rate = g_asio.rate;
    AsioResampler *rs = &g_asio.out_rs;
    /* up to a third of a second may wait (the runtime keeps its own queue depth, as with any output); past that the
     * game's frames are dropped */
    uint32_t room = (uint32_t)(g_asio.rate / 3) * 2;
    double step = (double)rate / g_asio.rate;
    int used = 0;
    if (!rs->primed) {
        rs->prev[0] = rs->next[0] = stereo[0];
        rs->prev[1] = rs->next[1] = stereo[1];
        rs->primed = 1;
        rs->pos = 0;
        used = 1;
    }
    for (;;) {
        while (rs->pos >= 1.0 && used < frames) {
            rs->prev[0] = rs->next[0]; rs->prev[1] = rs->next[1];
            rs->next[0] = stereo[used * 2]; rs->next[1] = stereo[used * 2 + 1];
            used++;
            rs->pos -= 1.0;
        }
        if (rs->pos >= 1.0) break;            /* every frame given is used */
        if (ring_count(&g_asio.out) + 2 > room) break;
        ring_push(&g_asio.out, rs->prev[0] + (rs->next[0] - rs->prev[0]) * (float)rs->pos);
        ring_push(&g_asio.out, rs->prev[1] + (rs->next[1] - rs->prev[1]) * (float)rs->pos);
        rs->pos += step;
    }
    return frames;
#else
    (void)stereo; (void)frames; (void)rate;
    return 0;
#endif
}

void port_input_asio_pull_s16(void (*pull)(int16_t *stereo, int frames, void *user), int rate, void *user)
{
#if defined(_WIN32)
    g_asio.pull_user = user;
    g_asio.pull_rate = rate > 0 ? rate : g_asio.rate;
    MemoryBarrier();
    g_asio.pull = pull;
#else
    (void)pull; (void)rate; (void)user;
#endif
}

int port_input_asio_queued(int rate)
{
#if defined(_WIN32)
    if (!port_input_asio_has(PORT_ASIO_OUTPUT)) return 0;
    if (rate <= 0) rate = g_asio.rate;
    return (int)((double)(ring_count(&g_asio.out) / 2) * rate / g_asio.rate);
#else
    (void)rate;
    return 0;
#endif
}

uint64_t port_input_asio_played(int rate)
{
#if defined(_WIN32)
    if (!port_input_asio_has(PORT_ASIO_OUTPUT)) return 0;
    if (rate <= 0) rate = g_asio.rate;
    uint64_t n = (uint64_t)InterlockedCompareExchange64(&g_asio.played, 0, 0);
    return rate == g_asio.rate ? n : (uint64_t)((double)n * rate / g_asio.rate);
#else
    (void)rate;
    return 0;
#endif
}

int port_input_asio_write_s16(const int16_t *pcm, int frames, int channels, int rate)
{
    float buf[1024];
    int done = 0;
    if (channels < 1 || !pcm) return 0;
    while (done < frames) {
        int n = frames - done > 512 ? 512 : frames - done;
        for (int i = 0; i < n; i++) {
            const int16_t *f = pcm + (size_t)(done + i) * channels;
            buf[i * 2] = f[0] / 32768.0f;
            buf[i * 2 + 1] = (channels > 1 ? f[1] : f[0]) / 32768.0f;
        }
        if (!port_input_asio_write(buf, n, rate)) return done;
        done += n;
    }
    return done;
}

int port_input_asio_driver_count(void)
{
#if defined(_WIN32)
    if (g_asio_driver_count < 0) asio_list_drivers();
    return g_asio_driver_count;
#else
    return 0;
#endif
}

const char *port_input_asio_driver_name(int i)
{
#if defined(_WIN32)
    return i >= 0 && i < port_input_asio_driver_count() ? g_asio_drivers[i].name : "";
#else
    (void)i;
    return "";
#endif
}
