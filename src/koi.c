// Native, click-through wallpaper. Keep the pond fixed on one surface.
#define _GNU_SOURCE
#include "fractional-scale.h"
#include "layer.h"
#include "viewporter.h"
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <errno.h>
#include <math.h>
#include <png.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <time.h>
#include <wayland-client.h>
#include <wayland-egl.h>

// Build-time appearance knobs. The defaults reproduce the stock pond exactly.
// KOI_CELLS caps the simulation lattice; KOI_PITCH is how many physical pixels
// wide one cell is drawn, so a smaller pitch gives a finer pond.
#ifndef KOI_CELLS
#define KOI_CELLS 112
#endif
#ifndef KOI_PITCH
#define KOI_PITCH 4
#endif

enum { SCALE_UNIT = 120 };
static int size = 480, fps = 60, logical_side, scale = SCALE_UNIT;
static int pixels, grid;
static int output_w, output_h, width, height, cells_w, cells_h;
static int offset_x, offset_y, left, top;
static bool full_damage = true;
static PFNEGLSWAPBUFFERSWITHDAMAGEKHRPROC swap_damage;
static bool desktop_snapshot;
static int native_size(int logical) {
    return (logical * scale + SCALE_UNIT / 2) / SCALE_UNIT;
}
static bool square_only, stats;
static volatile sig_atomic_t stopped;
static void stop(int sig) {
    (void)sig;
    stopped = 1;
}
static void die(const char *s) {
    fprintf(stderr, "koi: %s\n", s);
    exit(1);
}
static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec * 1e-9;
}
#include "swim.h"

static const char vertex[] = "#version 300 es\n"
                             "void main(){vec2 p=vec2((gl_VertexID<<1)&2,gl_VertexID&2);"
                             "gl_Position=vec4(p*2.-1.,0.,1.);}";
static const char sim_src[] = {
#include "pond.inc"
    0};
static const char draw_src[] = {
#include "dots.inc"
    0};

static EGLDisplay ed;
static EGLSurface surface;
static EGLContext context;
static GLuint sim, draw, layers[2], target;
static GLint t_loc, lighting_loc, joint_loc, traits_loc, dragon_loc, visitors_loc;

// The wall clock drives only the palette. Motion uses monotonic time so
// sleeping, waking and changing time zones cannot advance the fish.
static void update_lighting(void) {
    static time_t last = (time_t)-1;
    time_t stamp = time(NULL);
    if (stamp == last)
        return;
    const struct tm *local = localtime(&stamp);
    if (!local)
        return;
    last = stamp;
    float hour = local->tm_hour + local->tm_min / 60.f + local->tm_sec / 3600.f;
    static const struct {
        float hour, warmth, night;
    } sky[] = {
        {0, 0, 1},  {5, 0, 1},     {6.5f, .55f, .12f}, {10, 0, 0},
        {15, 0, 0}, {17.5f, 1, 0}, {19.5f, 0, 1},      {24, 0, 1},
    };
    for (size_t i = 1; i < sizeof sky / sizeof sky[0]; i++) {
        if (hour > sky[i].hour)
            continue;
        float u = (hour - sky[i - 1].hour) / (sky[i].hour - sky[i - 1].hour);
        u = u * u * (3 - 2 * u);
        glUniform2f(lighting_loc, (1 - u) * sky[i - 1].warmth + u * sky[i].warmth,
                    (1 - u) * sky[i - 1].night + u * sky[i].night);
        break;
    }
}

static GLuint compile(GLenum type, const char *src) {
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &src, NULL);
    glCompileShader(shader);
    GLint ok;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[4096];
        glGetShaderInfoLog(shader, sizeof log, NULL, log);
        die(log);
    }
    return shader;
}
static GLuint program(const char *fragment) {
    GLuint p = glCreateProgram();
    GLuint v = compile(GL_VERTEX_SHADER, vertex), f = compile(GL_FRAGMENT_SHADER, fragment);
    glAttachShader(p, v);
    glAttachShader(p, f);
    glLinkProgram(p);
    glDeleteShader(v);
    glDeleteShader(f);
    GLint ok;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[4096];
        glGetProgramInfoLog(p, sizeof log, NULL, log);
        die(log);
    }
    glUseProgram(p);
    glUniform1i(glGetUniformLocation(p, "field"), 1);
    return p;
}
static GLuint texture(int unit, int w, int h, const void *data, bool repeat) {
    GLuint tex;
    glActiveTexture(GL_TEXTURE0 + unit);
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    GLenum wrap = repeat ? GL_REPEAT : GL_CLAMP_TO_EDGE;
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, wrap);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wrap);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, data);
    return tex;
}
// Two low-resolution textures hold the color and shape of each mark.
// The final pass draws those marks at native pixel resolution.
static void configure_grid(void) {
    grid = pixels / KOI_PITCH < KOI_CELLS ? pixels / KOI_PITCH : KOI_CELLS;
    if (!grid)
        die("Output too small.");
    // Register the lattice to the pond, even if the surrounding canvas has
    // a fractional number of cells. The fish cross the seam without a jump.
    left = (offset_x * grid + pixels - 1) / pixels;
    top = (offset_y * grid + pixels - 1) / pixels;
    int cols = left + ((width - offset_x) * grid + pixels - 1) / pixels;
    int rows = top + ((height - offset_y) * grid + pixels - 1) / pixels;
    glUseProgram(draw);
    glUniform3f(glGetUniformLocation(draw, "canvas"), height, offset_x, offset_y);
    glUniform1f(glGetUniformLocation(draw, "pitch"), (float)pixels / grid);
    glUniform2f(glGetUniformLocation(draw, "origin"), left, top);
    glUseProgram(sim);
    glUniform2f(glGetUniformLocation(sim, "origin"), left, top);
    glUniform1f(glGetUniformLocation(sim, "resolution"), grid);
    if (cells_w == cols && cells_h == rows)
        return;
    cells_w = cols;
    cells_h = rows;
    if (stats)
        fprintf(stderr, "Pond %d, canvas %dx%d, grid %dx%d\n", pixels, width, height, cols, rows);
    glBindFramebuffer(GL_FRAMEBUFFER, target);
    glDeleteTextures(2, layers);
    const GLenum attachments[] = {GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1};
    for (int i = 0; i < 2; i++) {
        layers[i] = texture(2 + i, cols, rows, NULL, false);
        glFramebufferTexture2D(GL_FRAMEBUFFER, attachments[i], GL_TEXTURE_2D, layers[i], 0);
    }
    glDrawBuffers(2, attachments);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        die("Invalid framebuffer.");
}
static void start_gpu(struct wl_display *display, struct wl_egl_window *window) {
    ed = eglGetPlatformDisplay(display ? EGL_PLATFORM_WAYLAND_KHR : EGL_PLATFORM_SURFACELESS_MESA,
                               display, NULL);
    if (!eglInitialize(ed, NULL, NULL))
        die("EGL initialization failed.");
    EGLint props[] = {EGL_SURFACE_TYPE,
                      window ? EGL_WINDOW_BIT : EGL_PBUFFER_BIT,
                      EGL_RENDERABLE_TYPE,
                      EGL_OPENGL_ES3_BIT,
                      EGL_RED_SIZE,
                      8,
                      EGL_GREEN_SIZE,
                      8,
                      EGL_BLUE_SIZE,
                      8,
                      EGL_NONE};
    EGLConfig config;
    EGLint count;
    if (!eglChooseConfig(ed, props, &config, 1, &count) || count != 1)
        die("OpenGL ES 3 required.");
    EGLint ctx[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    context = eglCreateContext(ed, config, EGL_NO_CONTEXT, ctx);
    EGLint bounds[] = {EGL_WIDTH, width, EGL_HEIGHT, height, EGL_NONE};
    surface = window ? eglCreatePlatformWindowSurface(ed, config, window, NULL)
                     : eglCreatePbufferSurface(ed, config, bounds);
    if (!surface || !eglMakeCurrent(ed, surface, surface, context))
        die("Failed to create EGL surface.");
    if (window) {
        eglSwapInterval(ed, 0);
        const char *extensions = eglQueryString(ed, EGL_EXTENSIONS);
        if (extensions && strstr(extensions, "EGL_KHR_swap_buffers_with_damage"))
            swap_damage = (PFNEGLSWAPBUFFERSWITHDAMAGEKHRPROC)
                eglGetProcAddress("eglSwapBuffersWithDamageKHR");
    }
    glClearColor(0, 0, 0, 1);
    fprintf(stderr, "Renderer: %s\n", glGetString(GL_RENDERER));
    glDisable(GL_DITHER);
    sim = program(sim_src);
    t_loc = glGetUniformLocation(sim, "time");
    lighting_loc = glGetUniformLocation(sim, "lighting");
    joint_loc = glGetUniformLocation(sim, "spine[0]");
    traits_loc = glGetUniformLocation(sim, "traits[0]");
    glUniform4fv(glGetUniformLocation(sim, "pads[0]"), PADS, pads[0]);
    glUniform1i(glGetUniformLocation(sim, "heights"), 4);
    GLuint water_texture;
    glActiveTexture(GL_TEXTURE4);
    glGenTextures(1, &water_texture);
    glBindTexture(GL_TEXTURE_2D, water_texture);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_R16F, WATER, WATER);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    dragon_loc = glGetUniformLocation(sim, "dragon");
    visitors_loc = glGetUniformLocation(sim, "visitors");
    draw = program(draw_src);
    glUniform1i(glGetUniformLocation(draw, "colors"), 2);
    glUniform1i(glGetUniformLocation(draw, "marks"), 3);
    spawn();
    uint32_t motion_seed = seed;
    uint32_t noise[256 * 256];
    for (int i = 0; i < 256 * 256; i++)
        noise[i] = random32();
    seed = motion_seed;
    texture(1, 256, 256, noise, true);
    glGenFramebuffers(1, &target);
    configure_grid();
    if (glGetError())
        die("GPU initialization failed.");
}
// Bounds are in physical pixels from the top left. Only shade the square
// and the small areas around animals crossing its edges.
typedef struct {
    int x, y, w, h;
} Box;
// One permanent square plus a rectangle for each koi and the dragonfly.
enum { ANIMALS = FISH + 1 };
static Box areas[1 + ANIMALS];
static int count_areas;
static void include_animal(float x, float y, float radius) {
    if (x >= radius && y >= radius && x <= 1 - radius && y <= 1 - radius)
        return;
    int x0 = offset_x + floorf((x - radius) * pixels);
    int y0 = offset_y + floorf((y - radius) * pixels);
    int x1 = offset_x + ceilf((x + radius) * pixels);
    int y1 = offset_y + ceilf((y + radius) * pixels);
    if (x0 < 0)
        x0 = 0;
    if (y0 < 0)
        y0 = 0;
    if (x1 > width)
        x1 = width;
    if (y1 > height)
        y1 = height;
    if (x1 > x0 && y1 > y0)
        areas[count_areas++] = (Box){x0, y0, x1 - x0, y1 - y0};
}
static void draw_areas(bool simulation) {
    // Clear stale marks even when EGL returns an older back buffer.
    if (width != pixels || height != pixels)
        glClear(GL_COLOR_BUFFER_BIT);
    glEnable(GL_SCISSOR_TEST);
    for (int i = 0; i < count_areas; i++) {
        Box b = areas[i];
        if (simulation) {
            // The cell textures run downwards. Include partially covered cells.
            int x = left + (int)floor((double)(b.x - offset_x) * grid / pixels);
            int y = top + (int)floor((double)(b.y - offset_y) * grid / pixels);
            int x1 = left + (int)ceil((double)(b.x + b.w - offset_x) * grid / pixels);
            int y1 = top + (int)ceil((double)(b.y + b.h - offset_y) * grid / pixels);
            glScissor(x, y, x1 - x, y1 - y);
        } else {
            glScissor(b.x, height - b.y - b.h, b.w, b.h);
        }
        glDrawArrays(GL_TRIANGLES, 0, 3);
    }
    glDisable(GL_SCISSOR_TEST);
}
static bool present(void) {
    // The compositor also needs the old animal positions to erase them.
    static EGLint previous[ANIMALS * 4];
    static int old_count;
    EGLint rects[(1 + 2 * ANIMALS) * 4];
    for (int i = 0; i < count_areas; i++) {
        Box b = areas[i];
        rects[4 * i] = b.x;
        rects[4 * i + 1] = height - b.y - b.h;
        rects[4 * i + 2] = b.w;
        rects[4 * i + 3] = b.h;
    }
    memcpy(rects + count_areas * 4, previous, old_count * 4 * sizeof(EGLint));
    int count = count_areas + old_count;
    old_count = count_areas - 1;
    memcpy(previous, rects + 4, old_count * 4 * sizeof(EGLint));
    if (full_damage || !swap_damage) {
        full_damage = false;
        return eglSwapBuffers(ed, surface);
    }
    return swap_damage(ed, surface, rects, count);
}
static void paint(void) {
    areas[0] = (Box){offset_x, offset_y, pixels, pixels};
    count_areas = 1;
    int visitors = 0;
    for (int i = 0; i < FISH; i++)
        if (trips[i].active)
            visitors |= 1 << i;
    if (!square_only && (width != pixels || height != pixels)) {
        float pad = 1.f / grid;
        for (int i = 0; i < FISH; i++) {
            if (!trips[i].active)
                continue;
            float *mid = joints[i][BONES / 2];
            include_animal(mid[0], mid[1], .61f * traits[i][0] + pad);
        }
        if (flying)
            include_animal(dragon[0], dragon[1], .082f + pad);
    }
    glUseProgram(sim);
    update_lighting();
    glUniform1f(t_loc, elapsed);
    glUniform4fv(joint_loc, FISH * (BONES + 1), joints[0][0]);
    glUniform4fv(traits_loc, FISH, traits[0]);
    // Skip the solver's mirrored border on the way to the GPU.
    glActiveTexture(GL_TEXTURE4);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, STRIDE);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, WATER, WATER, GL_RED, GL_FLOAT, &water[current][1][1]);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    glUniform4fv(dragon_loc, 1, dragon);
    glUniform1i(visitors_loc, visitors);
    glBindFramebuffer(GL_FRAMEBUFFER, target);
    glViewport(0, 0, cells_w, cells_h);
    draw_areas(true);
    glUseProgram(draw);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, width, height);
    draw_areas(false);
}
static void snapshot(const char *path, double seconds) {
    if (!desktop_snapshot)
        width = height = pixels;
    if (width < pixels || height < pixels)
        die("Snapshot canvas must fit the pond.");
    offset_x = (width - pixels) / 2;
    offset_y = (height - pixels) / 2;
    if (square_only)
        margin = (Point){0, 0};
    else if (desktop_snapshot)
        margin = (Point){(float)offset_x / pixels, (float)offset_y / pixels};
    start_gpu(NULL, NULL);
    advance(seconds);
    paint();
    unsigned char *rgba = malloc((size_t)width * height * 4);
    if (!rgba)
        die("Cannot allocate PNG buffer.");
    glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    if (glGetError())
        die("Image readback failed.");
    png_image png = {
        .version = PNG_IMAGE_VERSION, .format = PNG_FORMAT_RGBA, .width = width, .height = height};
    if (!png_image_write_to_file(&png, path, 0, rgba, -width * 4, NULL))
        die(png.message);
    free(rgba);
}

static struct wl_display *display;
static struct wl_compositor *compositor;
static struct wp_viewporter *porter;
static struct wp_fractional_scale_manager_v1 *scale_manager;
static void preferred_scale(void *data, struct wp_fractional_scale_v1 *object, uint32_t value) {
    (void)data;
    (void)object;
    if (value > 0)
        scale = value;
}
static const struct wp_fractional_scale_v1_listener scale_events = {preferred_scale};
static struct zwlr_layer_shell_v1 *shell;
static struct wl_surface *root;
static struct wp_viewport *view;
static bool configured, ready = true;
static void global(void *data, struct wl_registry *reg, uint32_t name, const char *type,
                   uint32_t ver) {
    (void)data;
    (void)ver;
#define BIND(obj, iface)                                                                           \
    if (!strcmp(type, iface##_interface.name))                                                     \
    obj = wl_registry_bind(reg, name, &iface##_interface, 1)
    BIND(compositor, wl_compositor);
    BIND(porter, wp_viewporter);
    BIND(scale_manager, wp_fractional_scale_manager_v1);
    BIND(shell, zwlr_layer_shell_v1);
#undef BIND
}
static void removed(void *data, struct wl_registry *r, uint32_t name) {
    (void)data;
    (void)r;
    (void)name;
}
static const struct wl_registry_listener registry_listener = {global, removed};
static struct wl_surface *plane(void) {
    struct wl_surface *s = wl_compositor_create_surface(compositor);
    struct wl_region *region = wl_compositor_create_region(compositor);
    wl_surface_set_input_region(s, region);
    wl_region_add(region, 0, 0, INT32_MAX, INT32_MAX);
    wl_surface_set_opaque_region(s, region);
    wl_region_destroy(region);
    return s;
}
static void configure(void *data, struct zwlr_layer_surface_v1 *layer, uint32_t serial, uint32_t w,
                      uint32_t h) {
    (void)data;
    zwlr_layer_surface_v1_ack_configure(layer, serial);
    int side = size;
    if (!square_only) {
        if (!w || !h)
            die("No output dimensions received.");
        if (w < (unsigned)side)
            side = w;
        if (h < (unsigned)side)
            side = h;
    }
    output_w = square_only ? side : (int)w;
    output_h = square_only ? side : (int)h;
    margin = (Point){(output_w - side) * .5f / side, (output_h - side) * .5f / side};
    logical_side = side;
    wp_viewport_set_destination(view, output_w, output_h);
    full_damage = true;
    configured = true;
}
static void closed(void *data, struct zwlr_layer_surface_v1 *layer) {
    (void)data;
    (void)layer;
    stopped = 1;
}
static const struct zwlr_layer_surface_v1_listener layer_events = {configure, closed};
static void frame_done(void *data, struct wl_callback *cb, uint32_t time) {
    (void)data;
    (void)time;
    wl_callback_destroy(cb);
    ready = true;
}
static const struct wl_callback_listener frame_listener = {frame_done};
// Only output configuration and fractional scale can change the buffer.
// Animal movement never changes the viewport, surface or pond origin.
static void resize_canvas(struct wl_egl_window *window) {
    int w = native_size(output_w), h = native_size(output_h);
    if (width == w && height == h && pixels == native_size(logical_side))
        return;
    width = w;
    height = h;
    pixels = native_size(logical_side);
    offset_x = (width - pixels) / 2;
    offset_y = (height - pixels) / 2;
    full_damage = true;
    if (window) {
        wl_egl_window_resize(window, width, height, 0, 0);
        configure_grid();
    }
}
static void connect_desktop(bool report) {
    display = wl_display_connect(NULL);
    if (!display)
        die("Cannot connect to Wayland. Run Koi from a terminal inside your Wayland session.");
    struct wl_registry *registry = wl_display_get_registry(display);
    wl_registry_add_listener(registry, &registry_listener, NULL);
    if (wl_display_roundtrip(display) < 0)
        die("Cannot read the Wayland registry.");
    wl_registry_destroy(registry);
    if (report) {
        printf("wl_compositor                  %s\n", compositor ? "yes" : "missing");
        printf("zwlr_layer_shell_v1            %s\n", shell ? "yes" : "missing");
        printf("wp_viewporter                  %s\n", porter ? "yes" : "missing");
        printf("wp_fractional_scale_manager_v1 %s (optional)\n", scale_manager ? "yes" : "no");
    }
    if (!compositor)
        die("Missing Wayland interface wl_compositor.");
    if (!shell)
        die("This compositor does not advertise zwlr_layer_shell_v1.");
    if (!porter)
        die("This compositor does not advertise wp_viewporter.");
}
static struct wl_egl_window *open_desktop(void) {
    connect_desktop(false);
    root = plane();
    if (scale_manager) {
        struct wp_fractional_scale_v1 *fractional =
            wp_fractional_scale_manager_v1_get_fractional_scale(scale_manager, root);
        wp_fractional_scale_v1_add_listener(fractional, &scale_events, NULL);
    }
    // Bottom layer is above the wallpaper and behind normal windows.
    struct zwlr_layer_surface_v1 *layer =
        zwlr_layer_shell_v1_get_layer_surface(shell, root, NULL, 1, "koi-pond");
    zwlr_layer_surface_v1_add_listener(layer, &layer_events, NULL);
    zwlr_layer_surface_v1_set_exclusive_zone(layer, -1);
    if (square_only) {
        zwlr_layer_surface_v1_set_size(layer, size, size);
    } else {
        zwlr_layer_surface_v1_set_anchor(layer, 15);
        zwlr_layer_surface_v1_set_size(layer, 0, 0);
    }
    view = wp_viewporter_get_viewport(porter, root);
    wl_surface_commit(root);
    while (!configured && !stopped)
        if (wl_display_dispatch(display) < 0)
            die("Layer configuration failed.");
    resize_canvas(NULL);
    return wl_egl_window_create(root, width, height);
}
static void run(struct wl_egl_window *window) {
    double last = now(), due = last, period = 1. / fps;
    double start = last;
    clock_t cpu = clock();
    unsigned long frames = 0;
    struct pollfd fd = {.fd = wl_display_get_fd(display), .events = POLLIN};
    while (!stopped) {
        if (wl_display_dispatch_pending(display) < 0)
            break;
        double t = now();
        if (ready && t >= due) {
            // Freeze the simulation while frame callbacks are suspended.
            advance(fmin(t - last, .10));
            resize_canvas(window);
            paint();
            frames++;
            last = t;
            due += period;
            if (due <= t)
                due = t + period;
            ready = false;
            wl_callback_add_listener(wl_surface_frame(root), &frame_listener, NULL);
            if (!present())
                die("Failed to present the frame.");
            continue;
        }
        if (wl_display_flush(display) < 0 && errno != EAGAIN)
            break;
        int timeout = ready ? (int)ceil(1000. * (due - t)) : -1;
        int n = poll(&fd, 1, timeout);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 || (n > 0 && wl_display_dispatch(display) < 0))
            break;
    }
    if (stats && frames) {
        double wall = now() - start;
        fprintf(stderr, "%lu frames in %.2f s, %.1f fps, %.2f%% of one CPU core (client only)\n",
                frames, wall, frames / wall, 100. * (clock() - cpu) / CLOCKS_PER_SEC / wall);
    }
}
static unsigned number(char *s, unsigned min, unsigned max) {
    char *end;
    unsigned long v = strtoul(s, &end, 10);
    if (end == s || *end || v < min || v > max)
        die("Invalid numeric argument. See --help.");
    return v;
}
int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--check")) {
        connect_desktop(true);
        wl_display_disconnect(display);
        puts("Required Wayland protocols available. Run koi to test rendering.");
        return 0;
    }
    const char *image = NULL;
    pixels = 720; // Default for snapshots without an explicit size.
    double seconds = 0;
    if (getrandom(&seed, sizeof seed, 0) != sizeof seed)
        seed = (uint32_t)time(NULL);
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--square-only"))
            square_only = true;
        else if (!strcmp(argv[i], "--stats"))
            stats = true;
        else if (!strcmp(argv[i], "--size") && i + 1 < argc)
            size = pixels = number(argv[++i], 120, 2160);
        else if (!strcmp(argv[i], "--fps") && i + 1 < argc)
            fps = number(argv[++i], 10, 120);
        else if (!strcmp(argv[i], "--seed") && i + 1 < argc)
            seed = number(argv[++i], 0, UINT32_MAX);
        else if (!strcmp(argv[i], "--desktop") && i + 1 < argc) {
            char extra;
            if (sscanf(argv[++i], "%dx%d%c", &width, &height, &extra) != 2 || width < 120 ||
                height < 120 || width > 8192 || height > 8192)
                die("Use --desktop WIDTHxHEIGHT with --snapshot.");
            desktop_snapshot = true;
        } else if (!strcmp(argv[i], "--snapshot") && i + 1 < argc)
            image = argv[++i];
        else if (!strcmp(argv[i], "--seconds") && i + 1 < argc)
            seconds = number(argv[++i], 0, 600);
        else {
            puts("Koi | Live Wayland wallpaper\n\n"
                 "  koi --check          Check Wayland protocols without opening a surface\n"
                 "  koi [options]        Start the wallpaper, press Ctrl+C to stop\n\n"
                 "  --size N             Pond side, 120..2160 (default 480 logical pixels)\n"
                 "  --fps N              Frame cap, 10..120 (default 60)\n"
                 "  --square-only        Keep the existing background around the pond\n"
                 "  --seed N             Repeat a swim pattern (default random)\n"
                 "  --stats              Report frame rate and client CPU use on exit\n\n"
                 "  --snapshot FILE      Save a PNG (default 720 physical pixels) and exit\n"
                 "  --seconds N          Simulate 0..600 seconds before the snapshot\n"
                 "  --desktop WxH        Include the surrounding canvas in the snapshot");
            return strcmp(argv[i], "--help") != 0;
        }
    }
    if (desktop_snapshot && !image)
        die("--desktop requires --snapshot.");
    if (seconds && !image)
        die("--seconds requires --snapshot.");
    fprintf(stderr, "Seed %u, %d fps\n", seed, fps);
    struct wl_egl_window *window = NULL;
    if (image)
        snapshot(image, seconds);
    else {
        signal(SIGTERM, stop);
        signal(SIGINT, stop);
        window = open_desktop();
        start_gpu(display, window);
        run(window);
    }
    eglMakeCurrent(ed, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglDestroySurface(ed, surface);
    eglDestroyContext(ed, context);
    eglTerminate(ed);
    if (window)
        wl_egl_window_destroy(window);
    if (display)
        wl_display_disconnect(display);
    return 0;
}
