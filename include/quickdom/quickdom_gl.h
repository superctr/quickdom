// Copyright 2026 Ian Karlsson
//! \file
//! quickdom_gl: the document's drawing commands (qdom_paint's) drawn with nanovg in the host's OpenGL 2.1 context.
//! The host makes it once its context is current and draws each frame with it:
//!
//!     qdom_gl_t *gl = qdom_gl_create(dom);              // the context current
//!     ...
//!     if (qdom_frame(dom, now) || qdom_needs_paint(dom))
//!     {
//!         qdom_commands_t c = qdom_paint(dom, true);
//!         qdom_gl_draw(gl, &c, width, height, scale);    // into the current framebuffer, then swap
//!     }
//!     qdom_gl_destroy(gl);                              // the context current, before qdom_destroy
//!
//! The pictures of pixels (canvases' putImageData, <img>'s) come to it from the library without the host; the text
//! is drawn from the library's fonts. Linux (the system's GL) and Windows (opengl32, its newer functions loaded).
//!
//! A host that redraws only what changed keeps the frame in the renderer's own framebuffer instead:
//!
//!     qdom_commands_t c = qdom_paint(dom, true);
//!     qdom_gl_rect_t r[QDOM_GL_DAMAGE_MAX];
//!     int n = qdom_gl_damage(gl, &c, width, height, scale, r);   // what to show again: n rectangles, or all (-1)
//!     ...                                                        // the window's region invalidated, then at its exposure:
//!     qdom_gl_draw_retained(gl, &c, width, height, scale);       // the context current; then swap
//!
//! Each frame then draws again only the commands that cross what changed since the frame before, and copies the
//! whole frame into the current framebuffer, whose contents need not survive a swap.
#ifndef QUICKDOM_GL_H
#define QUICKDOM_GL_H

#include "quickdom/quickdom.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct qdom_gl qdom_gl_t;

//! The renderer, in the GL context current now; the library hands it every picture again. NULL when the context
//! cannot take it (no GL 2.1).
qdom_gl_t *qdom_gl_create(qdom_t *dom);
//! Its textures and buffers freed: the same context current.
void qdom_gl_destroy(qdom_gl_t *gl);
//! Freed without a call to GL, for a context that is gone or cannot be made current: its textures and buffers are left
//! to the context's own deletion.
void qdom_gl_abandon(qdom_gl_t *gl);
//! A frame's commands drawn into the current framebuffer: the viewport width by height CSS pixels, scale device
//! pixels to one (the framebuffer width * scale by height * scale), cleared first.
void qdom_gl_draw(qdom_gl_t *gl, const qdom_commands_t *commands, double width, double height, double scale);

//! The picture of a canvas the host draws (qdom_host_canvas's number): a texture of the host's in the renderer's
//! context, RGBA, width by height pixels, its first row the picture's top; 0 takes it away. The texture stays the
//! host's, to draw into and to delete (after it is taken away here, or the renderer is destroyed). The host says when
//! its pixels changed (qdom_host_canvas_changed). Needs no current context.
void qdom_gl_set_texture(qdom_gl_t *gl, int picture, unsigned texture, int width, int height);

//! The most rectangles qdom_gl_damage gives.
#define QDOM_GL_DAMAGE_MAX 8

//! A rectangle of the framebuffer in device pixels, from its top left corner.
typedef struct qdom_gl_rect
{
	int x, y, width, height;
} qdom_gl_rect_t;

//! What a frame's commands change of the frame qdom_gl_draw_retained drew last: the number of rectangles written to
//! rects (zero when nothing), or -1 for the whole framebuffer (the first frame, a new size or scale, most of it
//! changed, or no retained drawing: QDOM_FULL_REPAINT=1 in the environment, or a context without framebuffer blits).
//! Needs no current context.
int qdom_gl_damage(qdom_gl_t *gl, const qdom_commands_t *commands, double width, double height, double scale,
	qdom_gl_rect_t rects[QDOM_GL_DAMAGE_MAX]);
//! A frame's commands drawn as qdom_gl_draw draws them, into a framebuffer the renderer keeps between frames: only
//! the commands that cross what changed since the last call are drawn again there, then the whole frame is copied
//! into the current framebuffer, which must be single-sample (a multisampled one cannot take the copy). Draws
//! everything with qdom_gl_draw where retained drawing is off.
//! QDOM_SHOW_DAMAGE=1 tints the rectangles drawn again (over the copy, not in the frame kept);
//! QDOM_CHECK_REPAINT=1 draws each frame whole as well and logs an error where the two differ.
void qdom_gl_draw_retained(qdom_gl_t *gl, const qdom_commands_t *commands, double width, double height, double scale);
//! Retained drawing in effect (false: every frame drawn whole).
bool qdom_gl_retained(const qdom_gl_t *gl);

#ifdef __cplusplus
}
#endif

#endif
