/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/Noncopyable.h>
#include <AK/Optional.h>
#include <AK/OwnPtr.h>
#include <AK/Types.h>
#include <AK/kmalloc.h>
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <LibGfx/Forward.h>
#include <LibGfx/Rect.h>
#include <android/native_window.h>

namespace Ladybird {

// Shows the frames of a page in the window of its tab on the GPU: each frame goes into a texture, of which only the part
// that changed since the frame before is uploaded, and the texture is drawn into the window with OpenGL ES. Copying
// whole frames into the window on the CPU (ANativeWindow_lock) cost milliseconds each, mostly for swapping the red and
// blue channels and for locking the buffer (docs/android-performance.md in Lienka).
//
// The bytes of Ladybird's BGRA bitmaps go into an RGBA texture as they are, and the shader swaps the channels back. A
// BGRA texture (EXT_texture_format_BGRA8888) uploaded no faster on a Pixel 9 (Mali), so that extension is not needed.
//
// Every presenter lives on the engine thread, where the EGL context that all of them share stays current. Each has a
// window surface and a texture of its own in that context.
class WindowPresenter {
    AK_MAKE_NONCOPYABLE(WindowPresenter);
    AK_MAKE_NONMOVABLE(WindowPresenter);

public:
    AK_ALLOC_WITH_KMALLOC;

    // Takes over a reference to the window, which it releases even when it fails.
    static OwnPtr<WindowPresenter> create(ANativeWindow*);
    ~WindowPresenter();

    struct Result {
        bool is_presented { false };
        bool is_uploaded_in_full { false };
    };
    // Shows the frame, the top left part of the bitmap of the given size. The changed rectangle is what changed since
    // the frame that was presented before, or none if that is not known. The whole frame is uploaded when the texture
    // does not hold the frame before, such as for the first frame or after a resize.
    Result present(Gfx::Bitmap const&, Gfx::IntSize frame_size, Optional<Gfx::IntRect> changed_rect);

    // Lets go of the GPU resources of every presenter: the engine is stopping. Must come after the last presenter.
    static void destroy_shared_context();

private:
    WindowPresenter(ANativeWindow*, EGLSurface);

    bool prepare_texture(Gfx::Bitmap const&);
    void upload(Gfx::Bitmap const&, Gfx::IntRect);

    ANativeWindow* m_window { nullptr };
    EGLSurface m_surface { EGL_NO_SURFACE };
    // The window is gone (a surface that the application destroyed before the tab let go of it), so presenting fails.
    bool m_window_is_lost { false };

    GLuint m_texture { 0 };
    // The context that the texture belongs to: the shared context may be recreated after it was lost.
    u64 m_texture_context_generation { 0 };
    Gfx::IntSize m_texture_size;
    // Whether the texture holds the frame presented last, so a later frame only needs the part that changed since.
    bool m_texture_holds_presented_frame { false };
    Gfx::IntSize m_presented_frame_size;
    // Whether the texture holds the bytes of a BGRA bitmap, whose channels the shader swaps.
    bool m_texture_holds_swapped_channels { false };
};

}
