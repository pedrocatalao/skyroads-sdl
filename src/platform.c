#include "platform.h"
#include <stdlib.h>
#include <string.h>
#include <SDL.h>
#include "font8.h"

static SDL_Window   *win;
static SDL_Renderer *ren;
static SDL_Texture  *tex;
static uint32_t      rgba[VGA_W * VGA_H];
static SDL_mutex    *audio_lock;
static unsigned      keymask;
static int           lastch;

/* CRT effects: F10 toggles.  4x render target for sharp-bilinear scaling
 * ("antialias"), scanline overlay, phosphor-persistence motion blur. */
#define FX_SCALE 4
static int          fx_on = 0;      /* default: original look; F10 for CRT fx */
static SDL_Texture *fx_target, *fx_scan;
static uint8_t      fx_acc[VGA_W * VGA_H][3];   /* phosphor accumulator */
#define FX_PERSIST 214                          /* trail decay, /256 per frame */

void (*plat_f9_hook)(void);
volatile duint Time = 0;
static double tick_origin;

/* PIT divisor 0x19e4 = 6628 -> 1193182/6628 = 180.02 Hz int8?  The game's
 * comments say 36 volatile ticks/sec; miscasm chains 1:5.  Net: Time += 1
 * at ~36.4 Hz.  We derive Time from wall time. */
#define TICK_HZ (1193182.0 / 0x19e4 / 5.0)

double plat_now(void) {
    return (double)SDL_GetPerformanceCounter() / (double)SDL_GetPerformanceFrequency();
}

void plat_lock(void)   { if (audio_lock) SDL_LockMutex(audio_lock); }
void plat_unlock(void) { if (audio_lock) SDL_UnlockMutex(audio_lock); }

int plat_init(const char *title, int scale) {
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMECONTROLLER) != 0)
        return -1;
    audio_lock = SDL_CreateMutex();
    win = SDL_CreateWindow(title, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                           VGA_W * scale, VGA_H * scale * 6 / 5,   /* 4:3 aspect (200->240) */
                           SDL_WINDOW_ALLOW_HIGHDPI | SDL_WINDOW_RESIZABLE);
    if (!win) return -1;
    ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    if (!ren) ren = SDL_CreateRenderer(win, -1, 0);
    SDL_RenderSetLogicalSize(ren, VGA_W * 4, VGA_H * 4 * 6 / 5);
    tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ABGR8888,
                            SDL_TEXTUREACCESS_STREAMING, VGA_W, VGA_H);
    SDL_SetTextureScaleMode(tex, SDL_ScaleModeNearest);

    fx_target = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ABGR8888,
                                  SDL_TEXTUREACCESS_TARGET,
                                  VGA_W * FX_SCALE, VGA_H * FX_SCALE);
    if (fx_target) {
        SDL_SetTextureScaleMode(fx_target, SDL_ScaleModeLinear);
        /* scanline overlay: FX_SCALE rows per game line, last two darkened */
        fx_scan = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ABGR8888,
                                    SDL_TEXTUREACCESS_STATIC,
                                    1, VGA_H * FX_SCALE);
        static uint32_t scan[VGA_H * FX_SCALE];
        for (int y = 0; y < VGA_H * FX_SCALE; y++) {
            static const uint8_t a[FX_SCALE] = { 0, 0, 40, 96 };
            scan[y] = (uint32_t)a[y % FX_SCALE] << 24;   /* black, alpha only */
        }
        SDL_UpdateTexture(fx_scan, NULL, scan, 4);
        SDL_SetTextureBlendMode(fx_scan, SDL_BLENDMODE_BLEND);
    } else fx_on = 0;                       /* no render-target support */
    if (fx_target && SDL_getenv("SKYROADS_FX")) fx_on = 1;
    tick_origin = plat_now();
    return 0;
}

void plat_exit(int code) { exit(code); }

void plat_quit(void) {
    if (tex) SDL_DestroyTexture(tex);
    if (ren) SDL_DestroyRenderer(ren);
    if (win) SDL_DestroyWindow(win);
    SDL_Quit();
}

void plat_tick_update(void) {
    Time = (duint)((plat_now() - tick_origin) * TICK_HZ);
}


static char   osd_msg[32];
static double osd_until;

void plat_osd(const char *msg) {
    SDL_strlcpy(osd_msg, msg, sizeof osd_msg);
    osd_until = plat_now() + 1.5;
}

static void osd_draw(void) {
    if (plat_now() >= osd_until) return;
    int tx = 8, ty = 8;
    for (const char *p = osd_msg; *p; p++, tx += 8) {
        const uint8_t *g = font8_glyph(*p);
        if (!g) continue;
        for (int r = 0; r < 8; r++)
            for (int c = 0; c < 8; c++)
                if (g[r] & (0x80 >> c)) {
                    rgba[(ty + r + 1) * VGA_W + tx + c + 1] = 0xff000000u;
                    rgba[(ty + r) * VGA_W + tx + c] = 0xff40e0ffu;   /* amber */
                }
    }
}

void plat_present(void) {
    const uint8_t *src = vga_mem();
    for (int i = 0; i < VGA_W * VGA_H; i++) {
        const uint8_t *c = g_palette[src[i]];
        /* 6-bit DAC -> 8-bit */
        uint32_t r = (c[0] << 2) | (c[0] >> 4);
        uint32_t g = (c[1] << 2) | (c[1] >> 4);
        uint32_t b = (c[2] << 2) | (c[2] >> 4);
        if (fx_on) {
            /* phosphor persistence: bright pixels decay instead of vanishing */
            uint8_t *a = fx_acc[i];
            uint32_t dr = (uint32_t)a[0] * FX_PERSIST >> 8;
            uint32_t dg = (uint32_t)a[1] * FX_PERSIST >> 8;
            uint32_t db = (uint32_t)a[2] * FX_PERSIST >> 8;
            if (r > dr) dr = r;
            if (g > dg) dg = g;
            if (b > db) db = b;
            a[0] = (uint8_t)dr; a[1] = (uint8_t)dg; a[2] = (uint8_t)db;
            r = dr; g = dg; b = db;
        }
        rgba[i] = 0xff000000u | (b << 16) | (g << 8) | r;
    }
    osd_draw();
    SDL_UpdateTexture(tex, NULL, rgba, VGA_W * 4);
    if (fx_on && fx_target) {
        SDL_SetRenderTarget(ren, fx_target);
        SDL_RenderCopy(ren, tex, NULL, NULL);       /* nearest 4x: crisp pixels */
        SDL_RenderCopy(ren, fx_scan, NULL, NULL);   /* scanlines */
        SDL_SetRenderTarget(ren, NULL);
        SDL_RenderClear(ren);
        SDL_RenderCopy(ren, fx_target, NULL, NULL); /* linear: antialiased edge */
    } else {
        SDL_RenderClear(ren);
        SDL_RenderCopy(ren, tex, NULL, NULL);
    }
    /* SKYROADS_DUMP_FX=<dir>: capture the post-effects backbuffer ~1/s */
    const char *fxdir = SDL_getenv("SKYROADS_DUMP_FX");
    if (fxdir) {
        static int frame, last;
        int now = (int)SDL_GetTicks() / 1000;
        int every = SDL_getenv("SKYROADS_DUMP_FX_ALL") != NULL;
        if ((every && frame < 150) || (!every && now != last)) {
            last = now;
            int w, h;
            SDL_GetRendererOutputSize(ren, &w, &h);
            uint8_t *px = SDL_malloc((size_t)w * h * 4);
            if (px && !SDL_RenderReadPixels(ren, NULL, SDL_PIXELFORMAT_ABGR8888, px, w * 4)) {
                char path[1100];
                SDL_snprintf(path, sizeof path, "%s/fx_%03d.ppm", fxdir, frame++);
                FILE *f = fopen(path, "wb");
                if (f) {
                    fprintf(f, "P6\n%d %d\n255\n", w, h);
                    for (int i = 0; i < w * h; i++) fwrite(px + i * 4, 1, 3, f);
                    fclose(f);
                }
            }
            SDL_free(px);
        }
    }
    SDL_RenderPresent(ren);
    void plat_debug_dump(const uint8_t *fb, const uint8_t (*pal)[3]);
    plat_debug_dump(src, (const uint8_t (*)[3])g_palette);
}

static void toggle_fullscreen(void) {
    static int fs;
    fs = !fs;
    SDL_SetWindowFullscreen(win, fs ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0);
}

static void key_event(SDL_Keycode k, int down) {
    /* fullscreen: F11, Cmd-F (mac), Ctrl-F and Alt-Enter (the Windows
     * conventions — the GUI key is the Windows key there, which the OS
     * steals, issue #11 follow-up) */
    if (down && (k == SDLK_F11 ||
                 (k == SDLK_f && (SDL_GetModState() & (KMOD_GUI | KMOD_CTRL))) ||
                 (k == SDLK_RETURN && (SDL_GetModState() & KMOD_ALT)))) {
        toggle_fullscreen();
        return;
    }
    if (down && k == SDLK_F10 && fx_target) {   /* CRT effects on/off */
        fx_on = !fx_on;
        plat_osd(fx_on ? "CRT ON" : "CRT OFF");
        return;
    }
    if (down && k == SDLK_F9 && plat_f9_hook) {  /* music mode toggle */
        plat_f9_hook();
        return;
    }
    unsigned bit = 0;
    switch (k) {
    case SDLK_LEFT:  bit = K_LEFT;  break;
    case SDLK_RIGHT: bit = K_RIGHT; break;
    case SDLK_UP:    bit = K_UP;    break;
    case SDLK_DOWN:  bit = K_DOWN;  break;
    case SDLK_SPACE: bit = K_SPACE; break;
    case SDLK_ESCAPE: bit = K_ESC;  break;
    case SDLK_RETURN: bit = K_RET;  break;
    default: break;
    }
    if (down) {
        keymask |= bit;
        SDL_Keymod m = SDL_GetModState();
        if (k >= 'a' && k <= 'z' && (m & KMOD_CTRL))
            lastch = (int)(k - 'a' + 1);            /* DOS Ctrl+letter */
        else if (k >= 'a' && k <= 'z' && (m & KMOD_ALT)) {
            /* DOS Alt+letter ext codes — only the ones the editor uses */
            lastch = (k == 'r') ? 0x113 : (k == 'g') ? 0x122 :
                     (k == 'b') ? 0x130 : 0;
        } else if (k >= 32 && k < 127) {
            lastch = (int)k;
            if (m & KMOD_SHIFT) {                   /* editor's shifted keys */
                if (k >= 'a' && k <= 'z') lastch = (int)k - 32;
                else if (k == ';') lastch = ':';
                else if (k == '[') lastch = '{';
                else if (k == ']') lastch = '}';
                else if (k == '=') lastch = '+';
                else if (k == '8') lastch = '*';
            }
        }
        else if (k == SDLK_ESCAPE) lastch = 27;
        else if (k == SDLK_RETURN) lastch = 13;
        else if (k == SDLK_UP)    lastch = 0x148;
        else if (k == SDLK_DOWN)  lastch = 0x150;
        else if (k == SDLK_LEFT)  lastch = 0x14b;
        else if (k == SDLK_RIGHT) lastch = 0x14d;
        else if (k == SDLK_HOME)  lastch = 0x147;
        else if (k == SDLK_END)   lastch = 0x14f;
        else if (k == SDLK_INSERT) lastch = 0x152;
        else if (k == SDLK_DELETE) lastch = 0x153;
        else if (k >= SDLK_F1 && k <= SDLK_F8)      /* F9-F11 stay reserved */
            lastch = 0x13b + (int)(k - SDLK_F1);
    } else keymask &= ~bit;
}

int plat_shift_down(void) { return (SDL_GetModState() & KMOD_SHIFT) != 0; }

int plat_getch_ext(void) { return plat_getch(); }
void plat_sleep(int ms)  { SDL_Delay((Uint32)ms); }

/* Game controllers, read as the keyboard (the pinball-encore pattern):
 * every button becomes the key it stands for, so the game — demo playback
 * included — only ever knows keys.  Left stick gets hysteresis thresholds
 * so resting near the edge doesn't flutter. */
static SDL_GameController *pads[8];

static SDL_Keycode pad_key(Uint8 b) {
    switch (b) {
    case SDL_CONTROLLER_BUTTON_DPAD_LEFT:  return SDLK_LEFT;
    case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: return SDLK_RIGHT;
    case SDL_CONTROLLER_BUTTON_DPAD_UP:    return SDLK_UP;
    case SDL_CONTROLLER_BUTTON_DPAD_DOWN:  return SDLK_DOWN;
    case SDL_CONTROLLER_BUTTON_A:          return SDLK_SPACE;   /* jump   */
    case SDL_CONTROLLER_BUTTON_B:          return SDLK_SPACE;   /* jump too —
        * no face button means Esc: only the dedicated Back button exits  */
    case SDL_CONTROLLER_BUTTON_BACK:       return SDLK_ESCAPE;
    case SDL_CONTROLLER_BUTTON_START:      return SDLK_RETURN;  /* select */
    case SDL_CONTROLLER_BUTTON_Y:          return 'p';          /* pause  */
    default:                               return 0;
    }
}

/* Every input source holds keys in its OWN mask, and the game sees the OR
 * of all of them (plat_keys).  Sharing one mask was a bug: the stick
 * recentering while a shoulder was held released the shoulder's key —
 * "accelerating stops on its own" while steering. */
static unsigned padmask;                 /* pad buttons, from pad_hold[] */
static unsigned axmask;                  /* left stick                   */
static unsigned trigmask;                /* triggers                     */
static unsigned pad_hold[SDL_CONTROLLER_BUTTON_MAX];  /* bit per button  */
static int pad_ax[4], pad_trig[2];       /* stick/trigger held state     */

static unsigned key_bit(SDL_Keycode k) {
    switch (k) {
    case SDLK_LEFT:  return K_LEFT;
    case SDLK_RIGHT: return K_RIGHT;
    case SDLK_UP:    return K_UP;
    case SDLK_DOWN:  return K_DOWN;
    case SDLK_SPACE: return K_SPACE;
    case SDLK_ESCAPE: return K_ESC;
    case SDLK_RETURN: return K_RET;
    default:         return 0;
    }
}

static void pad_lastch(SDL_Keycode k) {  /* the typed-char channel */
    if (k == SDLK_ESCAPE) lastch = 27;
    else if (k == SDLK_RETURN) lastch = 13;
    else if (k == SDLK_UP)    lastch = 0x148;   /* menus navigate on the */
    else if (k == SDLK_DOWN)  lastch = 0x150;   /* DOS extended codes    */
    else if (k == SDLK_LEFT)  lastch = 0x14b;
    else if (k == SDLK_RIGHT) lastch = 0x14d;
    else if (k >= 32 && k < 127) lastch = (int)k;
}

static void pad_recompute(void) {
    padmask = 0;
    for (int i = 0; i < SDL_CONTROLLER_BUTTON_MAX; i++) padmask |= pad_hold[i];
}

static void pad_reset(void) {            /* whatever the pad held: let go */
    memset(pad_hold, 0, sizeof pad_hold);
    memset(pad_ax, 0, sizeof pad_ax);
    memset(pad_trig, 0, sizeof pad_trig);
    padmask = axmask = trigmask = 0;
}

static void pad_event(const SDL_Event *e) {
    switch (e->type) {
    case SDL_CONTROLLERDEVICEADDED: {
        SDL_GameController *p = SDL_GameControllerOpen(e->cdevice.which);
        if (!p) break;
        for (int i = 0; i < 8; i++)
            if (!pads[i]) { pads[i] = p; p = NULL; break; }
        if (p) SDL_GameControllerClose(p);          /* ninth pad: really? */
        break;
    }
    case SDL_CONTROLLERDEVICEREMOVED:
        for (int i = 0; i < 8; i++)
            if (pads[i] && SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(
                               pads[i])) == e->cdevice.which) {
                SDL_GameControllerClose(pads[i]);
                pads[i] = NULL;
            }
        pad_reset();
        break;
    case SDL_CONTROLLERBUTTONDOWN:
    case SDL_CONTROLLERBUTTONUP: {
        int down = (e->type == SDL_CONTROLLERBUTTONDOWN);
        Uint8 b = e->cbutton.button;
        if (b >= SDL_CONTROLLER_BUTTON_MAX) break;
        /* The shoulders feed both input channels at once: gas/brake into
         * the held-key mask, and the menu letters (X = edition switch,
         * E = editor) as the typed character menus read. */
        if (b == SDL_CONTROLLER_BUTTON_RIGHTSHOULDER) {
            pad_hold[b] = down ? K_UP : 0;
            if (down) lastch = 'e';
            pad_recompute();
            break;
        }
        if (b == SDL_CONTROLLER_BUTTON_LEFTSHOULDER) {
            pad_hold[b] = down ? K_DOWN : 0;
            if (down) lastch = 'x';
            pad_recompute();
            break;
        }
        SDL_Keycode k = pad_key(b);
        if (!k) break;
        pad_hold[b] = down ? key_bit(k) : 0;
        pad_recompute();
        if (down) pad_lastch(k);
        break;
    }
    case SDL_CONTROLLERAXISMOTION: {
        /* left stick -> arrows, triggers -> gas/brake; pressed past one
         * point and released short of another (on 12000 / off 8000) */
        if (e->caxis.axis == SDL_CONTROLLER_AXIS_TRIGGERRIGHT ||
            e->caxis.axis == SDL_CONTROLLER_AXIS_TRIGGERLEFT) {
            int t = (e->caxis.axis == SDL_CONTROLLER_AXIS_TRIGGERRIGHT) ? 0 : 1;
            unsigned bit = t ? K_DOWN : K_UP;
            if (!pad_trig[t] && e->caxis.value > 12000)
                { pad_trig[t] = 1; trigmask |= bit; }
            else if (pad_trig[t] && e->caxis.value < 8000)
                { pad_trig[t] = 0; trigmask &= ~bit; }
            break;
        }
        static const unsigned abit[4] = { K_LEFT, K_RIGHT, K_UP, K_DOWN };
        int v = e->caxis.value, idx = -1, on = 0;
        if (e->caxis.axis == SDL_CONTROLLER_AXIS_LEFTX)
            { idx = v < 0 ? 0 : 1; on = (v < -12000 || v > 12000); }
        else if (e->caxis.axis == SDL_CONTROLLER_AXIS_LEFTY)
            { idx = v < 0 ? 2 : 3; on = (v < -12000 || v > 12000); }
        else break;
        int off = (v > -8000 && v < 8000);
        static const int achar[4] = { 0x14b, 0x14d, 0x148, 0x150 };
        for (int i = (idx & ~1); i <= (idx | 1); i++) {
            int want = (i == idx) ? on : 0;     /* opposite side released */
            if (pad_ax[i] && (off || !want)) { pad_ax[i] = 0; axmask &= ~abit[i]; }
            else if (!pad_ax[i] && want && i == idx) {
                pad_ax[i] = 1; axmask |= abit[i];
                lastch = achar[i];              /* menus see the arrow too */
            }
        }
        break;
    }
    }
}

void plat_rumble(float low, float high, unsigned ms) {
    /* a pulse at least as strong as this still running is left alone */
    static float strength;
    static Uint32 until;
    Uint32 now = SDL_GetTicks();
    float s = low > high ? low : high;
    if (now < until && s < strength) return;
    strength = s;
    until = now + ms;
    for (int i = 0; i < 8; i++)
        if (pads[i])
            SDL_GameControllerRumble(pads[i], (Uint16)(low * 0xffff),
                                     (Uint16)(high * 0xffff), ms);
}

int plat_pump(void) {
    SDL_Event e;
    while (SDL_PollEvent(&e)) {
        if (e.type == SDL_QUIT) return 0;
        if (e.type == SDL_KEYDOWN) key_event(e.key.keysym.sym, 1);
        if (e.type == SDL_KEYUP) key_event(e.key.keysym.sym, 0);
        pad_event(&e);
    }
    return 1;
}

unsigned plat_keys(void) { return keymask | padmask | axmask | trigmask; }
int plat_getch(void) { int c = lastch; lastch = 0; return c; }

/* SKYROADS_DUMP=<dir>: write a numbered PPM of each ~second of video.
 * Debug aid for headless runs. */
void plat_debug_dump(const uint8_t *fb, const uint8_t (*pal)[3]) {
    static int frame, last;
    const char *dir = SDL_getenv("SKYROADS_DUMP");
    if (!dir) return;
    int now = (int)SDL_GetTicks() / 1000;
    if (now == last) return;
    last = now;
    char path[1100];
    SDL_snprintf(path, sizeof path, "%s/dump_%03d.ppm", dir, frame++);
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P6\n320 200\n255\n");
    for (int i = 0; i < 320 * 200; i++) {
        uint8_t px[3] = { (uint8_t)(pal[fb[i]][0] << 2), (uint8_t)(pal[fb[i]][1] << 2),
                          (uint8_t)(pal[fb[i]][2] << 2) };
        fwrite(px, 1, 3, f);
    }
    fclose(f);
}

const char *plat_pref_path(void) {
    static char *p;
    if (!p) p = SDL_GetPrefPath("SkyRoadsNative", "SkyRoads");
    return p ? p : "./";
}
const char *plat_base_path(void) {
    static char *p;
    if (!p) p = SDL_GetBasePath();
    return p;
}
