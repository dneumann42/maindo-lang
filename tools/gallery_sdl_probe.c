#define _GNU_SOURCE
#include <SDL3/SDL.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Explicit SDL FFI bindings resolve through dlsym, including JIT code. */
static bool (*real_present)(SDL_Renderer *);
static bool (*real_wait)(SDL_Event *, Sint32);
static SDL_Surface *(*read_pixels)(SDL_Renderer *, const SDL_Rect *);
static bool (*read_pixel)(SDL_Surface *, int, int, Uint8 *, Uint8 *, Uint8 *, Uint8 *);
static void (*free_surface)(SDL_Surface *);
static Uint8 menu_pixel[4];
static const char input[] = "+-++-++-+";
static unsigned next_input;
static bool ready;
static bool awaiting_frame;
static bool document_loaded;

enum { gallery_tab_events = 2, gallery_pointer_events = 30 };

static void mark(const char *name)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    fprintf(stderr, "gallery-bench %s %lld\n", name,
            (long long) now.tv_sec * 1000000000 + now.tv_nsec);
}

static bool sample_menu(SDL_Renderer *renderer, Uint8 pixel[4])
{
    const SDL_Rect rect = {180, 150, 1, 1};
    if (!read_pixels || !read_pixel || !free_surface) return false;
    SDL_Surface *surface = read_pixels(renderer, &rect);
    if (!surface) return false;
    const bool ok = read_pixel(surface, 0, 0, &pixel[0], &pixel[1], &pixel[2], &pixel[3]);
    free_surface(surface);
    return ok;
}

static bool present(SDL_Renderer *renderer)
{
    const bool duck = getenv("MAINDO_BENCH_DUCK") != NULL;
    Uint8 pixel[4];
    const bool verify = duck && (next_input == 0 || next_input == 15) && sample_menu(renderer, pixel);
    const bool ok = real_present(renderer);
    if (ok && !ready) {
        ready = true;
        if (verify) memcpy(menu_pixel, pixel, sizeof menu_pixel);
        mark("ready");
    } else if (ok && awaiting_frame) {
        awaiting_frame = false;
        mark("frame");
        if (verify && memcmp(menu_pixel, pixel, sizeof menu_pixel) != 0) mark("menu");
    }
    return ok;
}

static bool duck_event(SDL_Event *event)
{
    // Queue several distinct positions over the editor before moving to File.
    // The final three events drive the normal hover and click handlers.
    const char *document = getenv("MAINDO_BENCH_DUCK_TEXT");
    if (!document_loaded && document && *document) {
        event->type = SDL_EVENT_TEXT_INPUT;
        event->text.text = document;
        document_loaded = true;
        return true;
    }
    if (next_input == 0) mark("input");
    if (next_input < 13) {
        event->type = SDL_EVENT_MOUSE_MOTION;
        event->motion.x = next_input == 12 ? 110 : 300 + next_input;
        event->motion.y = next_input == 12 ? 14 : 200;
        awaiting_frame = next_input == 12;
    } else if (next_input < 15) {
        mark("input");
        event->type = next_input == 13 ? SDL_EVENT_MOUSE_BUTTON_DOWN : SDL_EVENT_MOUSE_BUTTON_UP;
        event->button.button = SDL_BUTTON_LEFT;
        event->button.x = 110;
        event->button.y = 14;
        awaiting_frame = true;
    } else {
        event->type = SDL_EVENT_QUIT;
    }
    ++next_input;
    return true;
}

static bool gallery_pointer_event(SDL_Event *event, bool form)
{
    /* Coordinates in the gallery's default 1280 x 800 window. */
    if (next_input < gallery_tab_events) {
        event->type = next_input == 0 ? SDL_EVENT_MOUSE_BUTTON_DOWN : SDL_EVENT_MOUSE_BUTTON_UP;
        event->button.button = SDL_BUTTON_LEFT;
        event->button.x = form ? 565 : 393;
        event->button.y = 183;
        mark("tab");
    } else if (next_input < gallery_tab_events + gallery_pointer_events) {
        if (form) {
            const bool entering = next_input % 2 == 0;
            event->type = SDL_EVENT_MOUSE_MOTION;
            event->motion.x = entering ? 300 : 190;
            event->motion.y = 366;
            mark(entering ? "enter" : "leave");
        } else {
            event->type = SDL_EVENT_MOUSE_WHEEL;
            event->wheel.y = -1;
            event->wheel.mouse_x = 300;
            event->wheel.mouse_y = 410;
            mark("input");
        }
    } else {
        event->type = SDL_EVENT_QUIT;
    }
    awaiting_frame = event->type != SDL_EVENT_QUIT;
    ++next_input;
    return true;
}

static bool wait_event(SDL_Event *event, Sint32 timeout)
{
    const bool duck = getenv("MAINDO_BENCH_DUCK") != NULL;
    const bool form = getenv("MAINDO_BENCH_FORM_HOVER") != NULL;
    const bool table = getenv("MAINDO_BENCH_TABLE") != NULL;
    const unsigned limit = table || form ? gallery_tab_events + gallery_pointer_events + 1 :
        (duck ? 16 : sizeof input);
    if (!ready || awaiting_frame || next_input >= limit)
        return real_wait(event, timeout);

    memset(event, 0, sizeof *event);
    if (table || form) return gallery_pointer_event(event, form);
    if (duck) return duck_event(event);
    if (next_input == sizeof input - 1) {
        event->type = SDL_EVENT_QUIT;
    } else {
        static char text[2];
        text[0] = input[next_input];
        event->type = SDL_EVENT_TEXT_INPUT;
        event->text.text = text;
        awaiting_frame = true;
        mark("input");
    }
    ++next_input;
    return true;
}

void *dlsym(void *handle, const char *symbol)
{
    void *(*lookup)(void *, const char *) = dlvsym(RTLD_NEXT, "dlsym", "GLIBC_2.2.5");
    void *target = lookup(handle, symbol);
    if (target && strcmp(symbol, "SDL_RenderPresent") == 0) {
        real_present = target;
        if (getenv("MAINDO_BENCH_DUCK")) {
            read_pixels = lookup(handle, "SDL_RenderReadPixels");
            read_pixel = lookup(handle, "SDL_ReadSurfacePixel");
            free_surface = lookup(handle, "SDL_DestroySurface");
        }
        return present;
    }
    if (target && strcmp(symbol, "SDL_WaitEventTimeout") == 0) {
        real_wait = target;
        return wait_event;
    }
    return target;
}
