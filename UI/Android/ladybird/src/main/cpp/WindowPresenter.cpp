/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "WindowPresenter.h"
#include <AK/Format.h>
#include <AK/NeverDestroyed.h>
#include <AK/StringView.h>
#include <AK/Vector.h>
#include <LibGfx/Bitmap.h>
#include <android/trace.h>
#include <string.h>

namespace Ladybird {

namespace {

// Draws the frame 1:1 into the top left corner of the window: each pixel is fetched from the row of the texture that it
// shows, so there is no filtering. The window's rows count from its bottom, the texture's from the frame's top.
constexpr auto vertex_shader_source = R"(#version 300 es
void main()
{
    vec2 corner = vec2(float(gl_VertexID & 1), float(gl_VertexID >> 1));
    gl_Position = vec4(corner * 2.0 - 1.0, 0.0, 1.0);
}
)"sv;

constexpr auto fragment_shader_source = R"(#version 300 es
precision highp float;
precision highp int;
uniform highp sampler2D u_frame;
uniform int u_window_height;
uniform bool u_swaps_red_and_blue;
out vec4 o_color;
void main()
{
    ivec2 position = ivec2(int(gl_FragCoord.x), int(float(u_window_height) - gl_FragCoord.y));
    vec4 texel = texelFetch(u_frame, position, 0);
    // A page's frame is opaque. BGRx bitmaps have no meaningful alpha.
    o_color = vec4(u_swaps_red_and_blue ? texel.bgr : texel.rgb, 1.0);
}
)"sv;

bool has_extension(char const* extensions, StringView name)
{
    if (!extensions)
        return false;
    for (auto extension : StringView { extensions, strlen(extensions) }.split_view(' ')) {
        if (extension == name)
            return true;
    }
    return false;
}

GLuint compile_shader(GLenum type, StringView source)
{
    auto shader = glCreateShader(type);
    auto const* characters = source.characters_without_null_termination();
    auto length = static_cast<GLint>(source.length());
    glShaderSource(shader, 1, &characters, &length);
    glCompileShader(shader);
    GLint is_compiled = GL_FALSE;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &is_compiled);
    if (is_compiled != GL_TRUE) {
        char log[512] {};
        glGetShaderInfoLog(shader, sizeof(log), nullptr, log);
        warnln("Ladybird: Could not compile a shader for presenting frames: {}", log);
        glDeleteShader(shader);
        return 0;
    }
    return shader;
}

// The EGL display, the context and the program that every presenter shares. The context stays current on the engine
// thread: with a presenter's window surface while it presents, else without a surface.
class SharedContext {
public:
    AK_ALLOC_WITH_KMALLOC;

    // Sets up EGL the first time. Null when the GPU cannot be used, which stays so.
    static SharedContext* the();
    static void destroy();

    ~SharedContext();

    EGLDisplay display() const { return m_display; }
    EGLConfig config() const { return m_config; }
    EGLint native_visual_id() const { return m_native_visual_id; }
    // Changes each time the context is recreated, which loses every texture in it.
    u64 generation() const { return m_generation; }

    // Makes the context current with the window surface, or with none.
    bool make_current(EGLSurface);
    void forget_surface(EGLSurface);

    // The context was lost, as after a GPU reset: everything in it is gone, so it is made anew.
    void recreate_lost_context();

    void draw(GLuint texture, bool swaps_red_and_blue, Gfx::IntSize window_size, Gfx::IntSize frame_size);

private:
    SharedContext() = default;
    bool initialize();
    bool create_context();
    void destroy_context();

    EGLDisplay m_display { EGL_NO_DISPLAY };
    EGLConfig m_config { nullptr };
    EGLint m_native_visual_id { 0 };
    EGLContext m_context { EGL_NO_CONTEXT };
    // What the context is current with when no presenter presents, where EGL cannot make it current without a surface.
    EGLSurface m_idle_surface { EGL_NO_SURFACE };
    EGLSurface m_current_surface { EGL_NO_SURFACE };
    bool m_is_current { false };
    u64 m_generation { 0 };

    GLuint m_program { 0 };
    GLint m_window_height_location { -1 };
    GLint m_swaps_red_and_blue_location { -1 };
};

struct SharedContextState {
    OwnPtr<SharedContext> context;
    bool has_failed { false };
};

// Only used on the engine thread.
SharedContextState& shared_context_state()
{
    static NeverDestroyed<SharedContextState> state;
    return *state;
}

SharedContext* SharedContext::the()
{
    auto& state = shared_context_state();
    if (!state.context && !state.has_failed) {
        auto context = adopt_own(*new SharedContext);
        if (context->initialize())
            state.context = move(context);
        else
            state.has_failed = true;
    }
    return state.context.ptr();
}

void SharedContext::destroy()
{
    shared_context_state().context = nullptr;
}

bool SharedContext::initialize()
{
    m_display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (m_display == EGL_NO_DISPLAY || !eglInitialize(m_display, nullptr, nullptr)) {
        warnln("Ladybird: Could not set up EGL to present frames: {:#x}", eglGetError());
        m_display = EGL_NO_DISPLAY;
        return false;
    }

    bool is_surfaceless_supported = has_extension(eglQueryString(m_display, EGL_EXTENSIONS), "EGL_KHR_surfaceless_context"sv);
    EGLint const config_attributes[] = {
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT | (is_surfaceless_supported ? 0 : EGL_PBUFFER_BIT),
        EGL_RED_SIZE, 8,
        EGL_GREEN_SIZE, 8,
        EGL_BLUE_SIZE, 8,
        EGL_ALPHA_SIZE, 8,
        EGL_DEPTH_SIZE, 0,
        EGL_STENCIL_SIZE, 0,
        EGL_NONE
    };
    EGLint config_count = 0;
    if (!eglChooseConfig(m_display, config_attributes, &m_config, 1, &config_count) || config_count < 1) {
        warnln("Ladybird: No EGL configuration to present frames with: {:#x}", eglGetError());
        return false;
    }
    eglGetConfigAttrib(m_display, m_config, EGL_NATIVE_VISUAL_ID, &m_native_visual_id);

    if (!is_surfaceless_supported) {
        EGLint const pbuffer_attributes[] = { EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE };
        m_idle_surface = eglCreatePbufferSurface(m_display, m_config, pbuffer_attributes);
        if (m_idle_surface == EGL_NO_SURFACE) {
            warnln("Ladybird: Could not create an EGL surface to present frames: {:#x}", eglGetError());
            return false;
        }
    }
    return create_context();
}

bool SharedContext::create_context()
{
    EGLint const context_attributes[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
    m_context = eglCreateContext(m_display, m_config, EGL_NO_CONTEXT, context_attributes);
    if (m_context == EGL_NO_CONTEXT) {
        warnln("Ladybird: Could not create an OpenGL ES context to present frames: {:#x}", eglGetError());
        return false;
    }
    ++m_generation;
    m_is_current = false;
    if (!make_current(EGL_NO_SURFACE))
        return false;

    auto vertex_shader = compile_shader(GL_VERTEX_SHADER, vertex_shader_source);
    auto fragment_shader = compile_shader(GL_FRAGMENT_SHADER, fragment_shader_source);
    if (!vertex_shader || !fragment_shader) {
        glDeleteShader(vertex_shader);
        glDeleteShader(fragment_shader);
        return false;
    }
    m_program = glCreateProgram();
    glAttachShader(m_program, vertex_shader);
    glAttachShader(m_program, fragment_shader);
    glLinkProgram(m_program);
    glDeleteShader(vertex_shader);
    glDeleteShader(fragment_shader);
    GLint is_linked = GL_FALSE;
    glGetProgramiv(m_program, GL_LINK_STATUS, &is_linked);
    if (is_linked != GL_TRUE) {
        char log[512] {};
        glGetProgramInfoLog(m_program, sizeof(log), nullptr, log);
        warnln("Ladybird: Could not link the program for presenting frames: {}", log);
        return false;
    }
    glUseProgram(m_program);
    glUniform1i(glGetUniformLocation(m_program, "u_frame"), 0);
    m_window_height_location = glGetUniformLocation(m_program, "u_window_height");
    m_swaps_red_and_blue_location = glGetUniformLocation(m_program, "u_swaps_red_and_blue");

    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_DITHER);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glClearColor(1, 1, 1, 1);
    return true;
}

void SharedContext::destroy_context()
{
    if (m_context == EGL_NO_CONTEXT)
        return;
    eglMakeCurrent(m_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    m_is_current = false;
    m_current_surface = EGL_NO_SURFACE;
    // NB: Destroying the context deletes the program and the textures in it.
    eglDestroyContext(m_display, m_context);
    m_context = EGL_NO_CONTEXT;
    m_program = 0;
}

SharedContext::~SharedContext()
{
    if (m_display == EGL_NO_DISPLAY)
        return;
    destroy_context();
    if (m_idle_surface != EGL_NO_SURFACE)
        eglDestroySurface(m_display, m_idle_surface);
    eglTerminate(m_display);
}

bool SharedContext::make_current(EGLSurface surface)
{
    if (m_context == EGL_NO_CONTEXT)
        return false;
    if (m_is_current && m_current_surface == surface)
        return true;
    auto target = surface == EGL_NO_SURFACE ? m_idle_surface : surface;
    if (!eglMakeCurrent(m_display, target, target, m_context)) {
        auto error = eglGetError();
        m_is_current = false;
        if (error == EGL_CONTEXT_LOST)
            recreate_lost_context();
        else
            warnln("Ladybird: Could not make the context for presenting frames current: {:#x}", error);
        return false;
    }
    m_is_current = true;
    m_current_surface = surface;
    return true;
}

// A surface is destroyed only once it is no longer current, so it is never left current: the window it draws into must
// be free for the next tab that the application shows in it.
void SharedContext::forget_surface(EGLSurface surface)
{
    if (m_is_current && m_current_surface == surface && !make_current(EGL_NO_SURFACE)) {
        eglMakeCurrent(m_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        m_is_current = false;
        m_current_surface = EGL_NO_SURFACE;
    }
}

void SharedContext::recreate_lost_context()
{
    warnln("Ladybird: The context for presenting frames was lost, creating it again");
    destroy_context();
    if (!create_context())
        destroy_context();
}

void SharedContext::draw(GLuint texture, bool swaps_red_and_blue, Gfx::IntSize window_size, Gfx::IntSize frame_size)
{
    // The part of the window that the frame does not cover, as during a resize, is white, as a page's canvas.
    glViewport(0, 0, window_size.width(), window_size.height());
    glClear(GL_COLOR_BUFFER_BIT);
    if (frame_size.is_empty())
        return;
    glViewport(0, window_size.height() - frame_size.height(), frame_size.width(), frame_size.height());
    glUseProgram(m_program);
    glUniform1i(m_window_height_location, window_size.height());
    glUniform1i(m_swaps_red_and_blue_location, swaps_red_and_blue ? 1 : 0);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, texture);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

}

OwnPtr<WindowPresenter> WindowPresenter::create(ANativeWindow* window)
{
    auto* context = SharedContext::the();
    if (!context) {
        ANativeWindow_release(window);
        return {};
    }
    // The window's buffers take the format of the configuration, at the size that the application gave the window.
    ANativeWindow_setBuffersGeometry(window, 0, 0, context->native_visual_id());
    auto surface = eglCreateWindowSurface(context->display(), context->config(), window, nullptr);
    if (surface == EGL_NO_SURFACE) {
        warnln("Ladybird: Could not create an EGL surface for a tab's window: {:#x}", eglGetError());
        ANativeWindow_release(window);
        return {};
    }
    auto presenter = adopt_own(*new WindowPresenter(window, surface));
    // Presenting never waits for the display to show a frame, which would hold up the engine thread and with it the
    // page's events. A frame that the display has not shown yet when the next arrives is not shown.
    if (context->make_current(surface))
        eglSwapInterval(context->display(), 0);
    return presenter;
}

WindowPresenter::WindowPresenter(ANativeWindow* window, EGLSurface surface)
    : m_window(window)
    , m_surface(surface)
{
}

WindowPresenter::~WindowPresenter()
{
    if (auto* context = shared_context_state().context.ptr()) {
        context->forget_surface(m_surface);
        if (m_texture && m_texture_context_generation == context->generation() && context->make_current(EGL_NO_SURFACE))
            glDeleteTextures(1, &m_texture);
        eglDestroySurface(context->display(), m_surface);
    }
    ANativeWindow_release(m_window);
}

void WindowPresenter::destroy_shared_context()
{
    SharedContext::destroy();
}

// Returns whether the texture kept what it held, or else was made anew.
bool WindowPresenter::prepare_texture(Gfx::Bitmap const& bitmap)
{
    auto& context = *SharedContext::the();
    if (m_texture && m_texture_context_generation == context.generation() && m_texture_size == bitmap.size())
        return true;

    if (m_texture && m_texture_context_generation == context.generation())
        glDeleteTextures(1, &m_texture);
    glGenTextures(1, &m_texture);
    m_texture_context_generation = context.generation();
    m_texture_size = bitmap.size();
    m_texture_holds_presented_frame = false;

    glBindTexture(GL_TEXTURE_2D, m_texture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, bitmap.width(), bitmap.height());
    return false;
}

void WindowPresenter::upload(Gfx::Bitmap const& bitmap, Gfx::IntRect rect)
{
    if (rect.is_empty())
        return;
    ATrace_beginSection("Ladybird upload frame");
    glBindTexture(GL_TEXTURE_2D, m_texture);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, static_cast<GLint>(bitmap.pitch() / sizeof(u32)));
    auto const* pixels = bitmap.scanline_u8(rect.y()) + static_cast<size_t>(rect.x()) * sizeof(u32);
    glTexSubImage2D(GL_TEXTURE_2D, 0, rect.x(), rect.y(), rect.width(), rect.height(), GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    ATrace_endSection();
}

WindowPresenter::Result WindowPresenter::present(Gfx::Bitmap const& bitmap, Gfx::IntSize frame_size, Optional<Gfx::IntRect> changed_rect)
{
    if (m_window_is_lost)
        return {};
    auto* context = SharedContext::the();
    if (!context || !context->make_current(m_surface))
        return {};

    bool swaps_red_and_blue = false;
    switch (bitmap.format()) {
    case Gfx::BitmapFormat::BGRA8888:
    case Gfx::BitmapFormat::BGRx8888:
        swaps_red_and_blue = true;
        break;
    case Gfx::BitmapFormat::RGBA8888:
    case Gfx::BitmapFormat::RGBx8888:
        break;
    case Gfx::BitmapFormat::Invalid:
        return {};
    }

    auto frame_rect = Gfx::IntRect { {}, frame_size }.intersected(bitmap.rect());
    bool kept_texture = prepare_texture(bitmap);
    // A frame of another size than the one before may show parts of the bitmap that the texture never got.
    bool uploads_in_full = !kept_texture || !m_texture_holds_presented_frame || !changed_rect.has_value()
        || frame_rect.size() != m_presented_frame_size || swaps_red_and_blue != m_texture_holds_swapped_channels;
    upload(bitmap, uploads_in_full ? frame_rect : changed_rect->intersected(frame_rect));

    EGLint window_width = 0;
    EGLint window_height = 0;
    eglQuerySurface(context->display(), m_surface, EGL_WIDTH, &window_width);
    eglQuerySurface(context->display(), m_surface, EGL_HEIGHT, &window_height);
    context->draw(m_texture, swaps_red_and_blue, { window_width, window_height }, frame_rect.size());

    ATrace_beginSection("Ladybird swap frame");
    bool is_swapped = eglSwapBuffers(context->display(), m_surface);
    ATrace_endSection();
    if (!is_swapped) {
        auto error = eglGetError();
        m_texture_holds_presented_frame = false;
        if (error == EGL_CONTEXT_LOST) {
            context->recreate_lost_context();
        } else if (error == EGL_BAD_SURFACE || error == EGL_BAD_NATIVE_WINDOW) {
            warnln("Ladybird: A tab's window is gone before the tab let go of it");
            m_window_is_lost = true;
        } else {
            warnln("Ladybird: Could not present a frame: {:#x}", error);
        }
        return {};
    }
    m_texture_holds_presented_frame = true;
    m_presented_frame_size = frame_rect.size();
    m_texture_holds_swapped_channels = swaps_red_and_blue;
    return { .is_presented = true, .is_uploaded_in_full = uploads_in_full };
}

}
