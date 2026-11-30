/* port_input: controllers for every recompiler's runtime, the same way (C, for C and C++ runtimes).
 *
 * SDL3.dll next to the game (loaded at run time: no SDL header or import library is needed to build) reads every
 * controller SDL knows: Xbox 360 / One / Series pads, DualShock 3 / 4, DualSense, Switch pads, USB adapters for
 * PS1 / PS2 / original Xbox / GameCube pads, generic pads (gamecontrollerdb.txt next to the game names their
 * buttons) and wheels. Each is read as one Xbox-layout pad (PortPad), so a runtime maps it to its console's pad by
 * position the way it already does.
 *
 * Settings: %APPDATA%\port-launcher\input.ini (every game), then input.ini in the game's folder (that game only,
 * key by key over the first), section [input]; the launcher's Controllers page writes them:
 *   controller          = auto | <SDL GUID>   which controller is player 1 (the others follow, as connected)
 *   vibration           = 1 | 0
 *   vibration_strength  = 0..200 (%)
 *   stick_deadzone      = 0..50 (%)          stick_sensitivity  = 10..300 (%)
 *   trigger_deadzone    = 0..50 (%)
 *   mouse_sensitivity   = 10..500 (%)        for runtimes with mouse look (port_input_settings)
 *   wheel_sensitivity   = 10..300 (%)        wheel_deadzone     = 0..30 (%)
 *   wheel_steering_axis = 0   wheel_throttle_axis = 2   wheel_brake_axis = 3   (the wheel's raw axes)
 *   wheel_pedals_full_at_min = 1   (pedals that report -32768 pressed, as most do)
 *   wheel_buttons       = a,b,x,y,lb,rb,back,start,ls,rs   (the wheel's buttons 0, 1, 2... as pad buttons)
 *   mapping.<GUID>      = <SDL mapping string>   (a remapped controller: SDL's own format)
 * Without SDL3.dll every call reports nothing connected: the runtime keeps its own input. */
#ifndef PORT_INPUT_H
#define PORT_INPUT_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PORT_INPUT_PADS 4

enum {
    PORT_BTN_A = 1u << 0,      /* bottom face button (Cross, Nintendo B) */
    PORT_BTN_B = 1u << 1,      /* right (Circle) */
    PORT_BTN_X = 1u << 2,      /* left (Square) */
    PORT_BTN_Y = 1u << 3,      /* top (Triangle) */
    PORT_BTN_LB = 1u << 4,
    PORT_BTN_RB = 1u << 5,
    PORT_BTN_BACK = 1u << 6,   /* Back / Select / Share / - */
    PORT_BTN_START = 1u << 7,  /* Start / Options / + */
    PORT_BTN_LS = 1u << 8,     /* stick presses */
    PORT_BTN_RS = 1u << 9,
    PORT_BTN_UP = 1u << 10,
    PORT_BTN_DOWN = 1u << 11,
    PORT_BTN_LEFT = 1u << 12,
    PORT_BTN_RIGHT = 1u << 13,
    PORT_BTN_GUIDE = 1u << 14,
    PORT_BTN_LT = 1u << 15,    /* triggers past a quarter, for runtimes with digital triggers */
    PORT_BTN_RT = 1u << 16,
};

typedef struct PortPad {
    int connected;
    int wheel;                 /* a wheel: lx is the steering, rt the throttle, lt the brake */
    uint32_t buttons;          /* PORT_BTN_* */
    float lx, ly, rx, ry;      /* -1..1 after dead zone and sensitivity; up is negative, as in SDL */
    float lt, rt;              /* 0..1 */
    char name[96];
    char guid[40];
} PortPad;

typedef struct PortInputSettings {
    int vibration;             /* 0 / 1 */
    int vibration_strength;    /* % */
    int stick_deadzone, stick_sensitivity, trigger_deadzone;   /* % */
    int mouse_sensitivity;     /* % */
    int wheel_sensitivity, wheel_deadzone;                      /* % */
} PortInputSettings;

/* Once, before anything else: exe_dir holds SDL3.dll and gamecontrollerdb.txt; game_dir the game's input.ini
 * (NULL: the PORT_INPUT_GAME_DIR environment variable, when set). 1 when SDL3 runs. */
/* For a host that already links SDL3 (call before port_input_start): resolve(name) returns that SDL's function of
 * the given name ("SDL_Init", ...), used instead of loading SDL3.dll. Windows. */
void port_input_set_sdl_resolver(void *(*resolve)(const char *name));

int port_input_start(const char *exe_dir, const char *game_dir);
/* The steering a game sees from a wheel's raw -1..1 (dead zone %, sensitivity %, curve: 100 straight). Each wheel can
 * have its own wheel_* settings in input.ini as wheel_<name>.<GUID>, over the general ones. */
float port_input_shape_wheel(float steer, int deadzone, int sensitivity, int linearity);
/* Once per frame, on the thread that reads the pads. */
void port_input_update(void);
/* Player index's controller as it stands after the last update. */
void port_input_pad(int index, PortPad *out);
/* Vibration, 0..1 per motor (low frequency, high frequency); any thread. Lasts until changed. */
void port_input_rumble(int index, float low, float high);
const PortInputSettings *port_input_settings(void);
/* Every controller connected now, for listings: count, then name / GUID of each (index < count). */
int port_input_count(void);
const char *port_input_device_name(int i);
const char *port_input_device_guid(int i);

/* ---------------------------------------------------------------- audio devices
 * The sound output and microphone the player chose in the launcher (Controllers page, "Audio"): [audio] output= and
 * input= in input.ini, the game's own file over the global one, as the device is named by the system (Windows: the
 * name in Sound settings, "Speakers (Realtek(R) Audio)"). "" = the system default. game_dir NULL: the
 * PORT_INPUT_GAME_DIR environment variable. They read the files themselves: no port_input_start needed. UTF-8. */
const char *port_input_audio_output(const char *game_dir);
const char *port_input_audio_input(const char *game_dir);
/* Whether a device name a backend lists is the chosen one: the same name, or its start (waveOut cuts names at 31
 * characters), ignoring case. */
int port_input_audio_is(const char *chosen, const char *name);
#if defined(_WIN32)
/* waveOutOpen's device number for the chosen output; WAVE_MAPPER (the default) when none is chosen or connected. */
unsigned port_input_waveout_device(const char *game_dir);
/* The chosen device's endpoint id (input 0: output, 1: microphone), for XAudio2's CreateMasteringVoice (szDeviceId)
 * or IMMDeviceEnumerator::GetDevice; NULL for the default or when it is not connected. */
const wchar_t *port_input_audio_endpoint(const char *game_dir, int input);
#endif

/* ---------------------------------------------------------------- audio interfaces (ASIO)
 * A USB / Thunderbolt audio interface with instrument and microphone inputs (Focusrite Scarlett, Behringer UMC,
 * PreSonus, Steinberg UR, M-Audio, a Real Tone Cable through ASIO4ALL...), opened through its ASIO driver the way
 * rs_asio (github.com/mdias/rs_asio) does for Rocksmith: low latency, each instrument on its own input channel, and
 * the game's sound out of the interface's own outputs. Windows; elsewhere nothing is running. Section [asio] of
 * input.ini (the game's own file over the global one), written by the launcher's Controllers page:
 *   driver         = <ASIO driver name, as in HKLM\SOFTWARE\ASIO>   ("", "none": no interface)
 *   instrument1    = 1      input channel of the first instrument (1-based; 0 = none)
 *   instrument2    = 0      a second instrument (bass, a second guitar)
 *   mic            = 0      the microphone's input channel
 *   output         = 1      the game's sound through the interface (outputs output_channel and the next)
 *   output_channel = 1
 *   buffer         = 0      samples per buffer (0: the driver's own choice; 64..256 for playing)
 *   rate           = 48000  asked of the driver (0: as it is set)
 * A runtime calls port_input_asio_start once; when it returns 1 it reads the inputs at its own rate (resampled
 * here) and, when port_input_asio_has(PORT_ASIO_OUTPUT), writes its mixed sound there instead of its usual output. */
enum { PORT_ASIO_INSTRUMENT1 = 0, PORT_ASIO_INSTRUMENT2 = 1, PORT_ASIO_MIC = 2, PORT_ASIO_OUTPUT = 3 };
/* Opens the chosen interface (game_dir NULL: PORT_INPUT_GAME_DIR). 1 when it runs; again: the same answer. */
int port_input_asio_start(const char *game_dir);
void port_input_asio_stop(void);
int port_input_asio_rate(void);                  /* the interface's sample rate; 0 when not running */
int port_input_asio_has(int source);             /* PORT_ASIO_*: that input or the output is running */
const char *port_input_asio_channel_name(int source);   /* the driver's name for the input ("Input 1", "Inst 1") */
/* Mono samples -1..1 of an input at rate (0: the interface's), oldest first; returns how many there were (up to
 * frames). Kept short: what the game did not read within a few buffers is dropped, so it stays live. Any one thread. */
int port_input_asio_read(int source, float *out, int frames, int rate);
/* The game's sound, interleaved stereo -1..1 at rate (0: the interface's); returns frames taken (0: no output).
 * Any one thread. The _s16 form takes 16-bit samples, mono or stereo (channels 1 or 2, more: the first two). */
int port_input_asio_write(const float *stereo, int frames, int rate);
int port_input_asio_write_s16(const int16_t *pcm, int frames, int channels, int rate);
/* For a runtime's pacing, as with its usual output: frames written and not yet played, and frames played since the
 * start (both counted at rate; 0: the interface's). */
int port_input_asio_queued(int rate);
/* Or the interface asks for the sound itself (a runtime whose output is pulled by a callback): pull fills frames of
 * 16-bit stereo at rate, on the driver's thread, as soon as the queue holds less than a buffer. NULL stops it.
 * Then the runtime does not call port_input_asio_write. */
void port_input_asio_pull_s16(void (*pull)(int16_t *stereo, int frames, void *user), int rate, void *user);
uint64_t port_input_asio_played(int rate);
/* The ASIO drivers installed for this process's width, for listings. */
int port_input_asio_driver_count(void);
const char *port_input_asio_driver_name(int i);

#ifdef __cplusplus
}
#endif
#endif
