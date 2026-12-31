// NX Shelf on the console: screen, buttons, on-screen keyboard and the
// install backend for the shared UI in ui.c.
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <switch.h>

#include "../../ui.h"
#include "../../util.h"
#include "backend_nx.h"

#define CONFIG_DIR "sdmc:/config/nxshelf"

static PadState g_pad;
static Framebuffer g_fb;
static NxBackend *g_backend;

static bool p_present(void *ctx, const Canvas *c) {
    (void)ctx;
    u32 stride;
    u8 *dst = framebufferBegin(&g_fb, &stride); // waits for the display, which paces the UI
    for (int y = 0; y < c->h; y++) memcpy(dst + (size_t)y * stride, c->px + (size_t)y * c->w, (size_t)c->w * 4);
    framebufferEnd(&g_fb);
    return appletMainLoop();
}

static unsigned map_buttons(u64 b) {
    static const struct { u64 from; unsigned to; } map[] = {
        {HidNpadButton_A, KEY_A}, {HidNpadButton_B, KEY_B}, {HidNpadButton_X, KEY_X}, {HidNpadButton_Y, KEY_Y},
        {HidNpadButton_AnyUp, KEY_UP}, {HidNpadButton_AnyDown, KEY_DOWN}, {HidNpadButton_AnyLeft, KEY_LEFT},
        {HidNpadButton_AnyRight, KEY_RIGHT}, {HidNpadButton_L, KEY_L}, {HidNpadButton_R, KEY_R},
        {HidNpadButton_ZL, KEY_ZL}, {HidNpadButton_ZR, KEY_ZR}, {HidNpadButton_Plus, KEY_PLUS},
        {HidNpadButton_Minus, KEY_MINUS}};
    unsigned out = 0;
    for (size_t i = 0; i < sizeof map / sizeof map[0]; i++)
        if (b & map[i].from) out |= map[i].to;
    return out;
}

static void p_poll(void *ctx, unsigned *down, unsigned *held) {
    (void)ctx;
    padUpdate(&g_pad);
    *down = map_buttons(padGetButtonsDown(&g_pad));
    *held = map_buttons(padGetButtons(&g_pad));
}

static unsigned p_held(void *ctx) {
    (void)ctx;
    padUpdate(&g_pad);
    return map_buttons(padGetButtons(&g_pad));
}

static bool p_edit_text(void *ctx, const char *header, const char *guide, char *text, size_t len) {
    (void)ctx;
    SwkbdConfig kbd;
    if (R_FAILED(swkbdCreate(&kbd, 0))) return false;
    swkbdConfigMakePresetDefault(&kbd);
    swkbdConfigSetHeaderText(&kbd, header);
    swkbdConfigSetGuideText(&kbd, guide);
    swkbdConfigSetInitialText(&kbd, text);
    // One line, as long as the caller has room for (an access token is 64
    // characters, an address can be longer).
    swkbdConfigSetReturnButtonFlag(&kbd, 0);
    swkbdConfigSetStringLenMax(&kbd, (u32)(len - 1 < 500 ? len - 1 : 500));
    char out[512] = {0};
    Result rc = swkbdShow(&kbd, out, sizeof out < len ? sizeof out : len);
    swkbdClose(&kbd);
    if (R_FAILED(rc)) return false;
    str_copy(text, len, out);
    return true;
}

static bool p_backend_open(void *ctx, bool to_sd, InstallBackend *out, char *err, size_t errlen) {
    (void)ctx;
    g_backend = nx_backend_open(to_sd, err, errlen);
    if (!g_backend) return false;
    nx_backend_interface(g_backend, out);
    return true;
}

static void p_backend_close(void *ctx) {
    (void)ctx;
    nx_backend_close(g_backend);
    g_backend = NULL;
}

// Asked of the content storage itself, the same figure the installer checks
// before it starts writing.
static int64_t p_free_space(void *ctx, bool sd) {
    (void)ctx;
    NcmContentStorage storage;
    s64 size = -1;
    if (R_FAILED(ncmInitialize())) return -1;
    if (R_SUCCEEDED(ncmOpenContentStorage(&storage, sd ? NcmStorageId_SdCard : NcmStorageId_BuiltInUser))) {
        if (R_FAILED(ncmContentStorageGetFreeSpaceSize(&storage, &size))) size = -1;
        ncmContentStorageClose(&storage);
    }
    ncmExit();
    return size;
}

// Stay awake and run at full speed while data is moving.
static void p_set_working(void *ctx, bool on) {
    (void)ctx;
    appletSetAutoSleepDisabled(on);
    appletSetMediaPlaybackState(on);
    appletSetCpuBoostMode(on ? ApmCpuBoostMode_FastLoad : ApmCpuBoostMode_Normal);
}

// Without a screen or a font there is no UI: say why on the text console.
static void fatal_screen(const char *what) {
    consoleInit(NULL);
    printf("\n NX Shelf could not start: %s\n\n Press + to exit.\n", what);
    while (appletMainLoop()) {
        padUpdate(&g_pad);
        if (padGetButtonsDown(&g_pad) & HidNpadButton_Plus) break;
        consoleUpdate(NULL);
    }
    consoleExit(NULL);
}

// libnx's switch for how the program leaves: 0 returns to whatever loaded it
// (the Homebrew Menu), 1 ends the title and goes to the HOME Menu.
extern u32 __nx_applet_exit_mode;

int main(int argc, char **argv) {
    // The HOME Menu forwarder (forwarder/) passes this. There is no Homebrew
    // Menu to return to then, and a title must tell the system it is ending,
    // or the console says the software was closed because of an error.
    for (int i = 1; i < argc; i++)
        if (strcmp(argv[i], "--from-home-menu") == 0) __nx_applet_exit_mode = 1;
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    padInitializeDefault(&g_pad);

    // The console's own font: covers Latin and Japanese, no file needed.
    PlFontData font;
    bool have_font = R_SUCCEEDED(plInitialize(PlServiceType_User));
    if (have_font && (R_FAILED(plGetSharedFontByType(&font, PlSharedFontType_Standard)) || !gfx_font_init(font.address, font.size))) {
        plExit();
        have_font = false;
    }
    if (!have_font) {
        fatal_screen("the system font is not available");
        return 1;
    }
    if (R_FAILED(framebufferCreate(&g_fb, nwindowGetDefault(), SCREEN_W, SCREEN_H, PIXEL_FORMAT_RGBA_8888, 2))) {
        plExit();
        fatal_screen("the screen could not be set up");
        return 1;
    }
    framebufferMakeLinear(&g_fb);

    // Larger receive buffers than the default make a real difference for
    // multi-gigabyte transfers.
    static const SocketInitConfig socket_config = {
        .tcp_tx_buf_size = 0x8000,
        .tcp_rx_buf_size = 0x100000,
        .tcp_tx_buf_max_size = 0x80000,
        .tcp_rx_buf_max_size = 0x400000,
        .udp_tx_buf_size = 0x2400,
        .udp_rx_buf_size = 0xA500,
        .sb_efficiency = 8,
        .num_bsd_sessions = 3,
        .bsd_service_type = BsdServiceType_User,
    };
    bool net = R_SUCCEEDED(socketInitialize(&socket_config)) || R_SUCCEEDED(socketInitializeDefault());

    mkdir("sdmc:/config", 0777);
    const AppletType type = appletGetAppletType();
    Platform platform = {
        .present = p_present,
        .poll = p_poll,
        .held = p_held,
        .edit_text = p_edit_text,
        .backend_open = p_backend_open,
        .backend_close = p_backend_close,
        .free_space = p_free_space,
        .set_working = p_set_working,
        .config_dir = CONFIG_DIR,
        .keys_path = "sdmc:/switch/prod.keys",
        .network_ok = net,
        .keyboard_available = type == AppletType_Application || type == AppletType_SystemApplication,
    };
    app_run(&platform);

    if (net) socketExit();
    framebufferClose(&g_fb);
    plExit();
    return 0;
}
