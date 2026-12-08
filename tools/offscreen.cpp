// Copyright 2026 Ian Karlsson
// The page drawn by quickdom_gl in an EGL surfaceless context (the GPU's, or Mesa's llvmpipe), into a framebuffer of
// colours and a stencil, read back: qdom-run --shot.
#include "shots.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#define GL_GLEXT_PROTOTYPES
#include <GL/gl.h>
#include <GL/glext.h>

#include "quickdom/quickdom_gl.h"

namespace
{

EGLDisplay open_display()
{
	auto platform = reinterpret_cast<PFNEGLGETPLATFORMDISPLAYEXTPROC>(eglGetProcAddress("eglGetPlatformDisplayEXT"));
	if (platform)
	{
		EGLDisplay d = platform(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, nullptr);
		if (d != EGL_NO_DISPLAY)
			return d;
	}
	return eglGetDisplay(EGL_DEFAULT_DISPLAY);
}

} // namespace

struct Offscreen
{
	EGLDisplay dpy = EGL_NO_DISPLAY;
	EGLContext ctx = EGL_NO_CONTEXT;
	GLuint fbo = 0, rb[2] = { 0, 0 };
	int fw = 0, fh = 0;
	qdom_gl_t *gl = nullptr;

	~Offscreen()
	{
		if (ctx != EGL_NO_CONTEXT)
		{
			qdom_gl_destroy(gl);
			glDeleteRenderbuffers(2, rb);
			glDeleteFramebuffers(1, &fbo);
			eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
			eglDestroyContext(dpy, ctx);
		}
		if (dpy != EGL_NO_DISPLAY)
			eglTerminate(dpy);
	}

	//! A context current, a framebuffer of fw by fh pixels bound, quickdom_gl made in it.
	bool open(qdom_t *dom, int width, int height, std::string &error)
	{
		fw = width;
		fh = height;
		dpy = open_display();
		EGLint major = 0, minor = 0;
		if (dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, &major, &minor))
		{
			dpy = EGL_NO_DISPLAY;
			error = "no EGL display";
			return false;
		}
		if (!eglBindAPI(EGL_OPENGL_API))
		{
			error = "EGL offers no OpenGL";
			return false;
		}
		// no surface: a pbuffer's configuration, or any (a window's is the default)
		EGLConfig config;
		EGLint count = 0;
		for (EGLint surface : { EGL_PBUFFER_BIT, 0 })
		{
			const EGLint want[] = { EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT, EGL_SURFACE_TYPE, surface, EGL_NONE };
			if (eglChooseConfig(dpy, want, &config, 1, &count) && count > 0)
				break;
		}
		if (count < 1)
		{
			error = "no EGL configuration for OpenGL";
			return false;
		}
		ctx = eglCreateContext(dpy, config, EGL_NO_CONTEXT, nullptr);
		if (ctx == EGL_NO_CONTEXT || !eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx))
		{
			if (ctx != EGL_NO_CONTEXT)
				eglDestroyContext(dpy, ctx);
			ctx = EGL_NO_CONTEXT;
			error = "no surfaceless OpenGL context";
			return false;
		}
		glGenFramebuffers(1, &fbo);
		glBindFramebuffer(GL_FRAMEBUFFER, fbo);
		glGenRenderbuffers(2, rb);
		glBindRenderbuffer(GL_RENDERBUFFER, rb[0]);
		glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, fw, fh);
		glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb[0]);
		glBindRenderbuffer(GL_RENDERBUFFER, rb[1]);
		glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, fw, fh);
		glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, rb[1]);
		if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
		{
			error = "no framebuffer";
			return false;
		}
		gl = qdom_gl_create(dom);
		if (!gl)
		{
			error = "quickdom_gl could not start in the context (no OpenGL 2.1?)";
			return false;
		}
		return true;
	}

	void read(Image &out)
	{
		glFinish();
		out.width = fw;
		out.height = fh;
		std::vector<uint8_t> rows(size_t(fw) * size_t(fh) * 4);
		glBindFramebuffer(GL_FRAMEBUFFER, fbo);
		glPixelStorei(GL_PACK_ALIGNMENT, 1);
		glReadPixels(0, 0, fw, fh, GL_RGBA, GL_UNSIGNED_BYTE, rows.data());
		// GL's rows from the bottom
		out.rgba.resize(rows.size());
		const size_t stride = size_t(fw) * 4;
		for (int y = 0; y < fh; y++)
			std::copy_n(rows.data() + size_t(fh - 1 - y) * stride, stride, out.rgba.data() + size_t(y) * stride);
		for (size_t i = 3; i < out.rgba.size(); i += 4)
			out.rgba[i] = 255;
	}
};

namespace
{
//! The context Retained keeps, which a picture is drawn in too (two on one EGL display would end each other's)
Offscreen *g_open = nullptr;
}

bool draw_offscreen(qdom_t *dom, int width, int height, double scale, Image &out, std::string &error)
{
	Offscreen own;
	Offscreen *o = g_open;
	const int fw = int(std::lrint(width * scale)), fh = int(std::lrint(height * scale));
	if (o && (o->fw != fw || o->fh != fh))
	{
		error = "the frames were drawn at another size";
		return false;
	}
	if (!o && !own.open(dom, fw, fh, error))
		return false;
	if (!o)
		o = &own;
	// the frame as it is, the caret left out: a still picture
	const qdom_commands_t c = qdom_paint(dom, false);
	glBindFramebuffer(GL_FRAMEBUFFER, o->fbo);
	qdom_gl_draw(o->gl, &c, width, height, scale);
	o->read(out);
	return true;
}

Retained::Retained() = default;

Retained::~Retained()
{
	close();
}

void Retained::close()
{
	if (g_open == m_offscreen)
		g_open = nullptr;
	delete m_offscreen;
	m_offscreen = nullptr;
}

bool Retained::open(qdom_t *dom, int width, int height, double scale, std::string &error)
{
	m_offscreen = new Offscreen();
	m_width = width;
	m_height = height;
	m_scale = scale;
	if (m_offscreen->open(dom, int(std::lrint(width * scale)), int(std::lrint(height * scale)), error))
	{
		g_open = m_offscreen;
		return true;
	}
	delete m_offscreen;
	m_offscreen = nullptr;
	return false;
}

void Retained::frame(qdom_t *dom)
{
	const auto t0 = std::chrono::steady_clock::now();
	const qdom_commands_t c = qdom_paint(dom, true);
	qdom_gl_rect_t r[QDOM_GL_DAMAGE_MAX];
	const int n = qdom_gl_damage(m_offscreen->gl, &c, m_width, m_height, m_scale, r);
	const int64_t all = int64_t(m_offscreen->fw) * m_offscreen->fh;
	int64_t area = 0;
	for (int k = 0; k < n; k++)
		area += int64_t(r[k].width) * r[k].height;
	glBindFramebuffer(GL_FRAMEBUFFER, m_offscreen->fbo);
	// (nothing to draw is drawn all the same when each frame is checked: the frame kept is compared)
	static const bool check = [] {
		const char *v = getenv("QDOM_CHECK_REPAINT");
		return v && *v && strcmp(v, "0");
	}();
	if (n != 0 || check)
		qdom_gl_draw_retained(m_offscreen->gl, &c, m_width, m_height, m_scale);
	glFinish();
	frames++;
	if (n < 0)
		full++;
	pixels += n < 0 ? all : area;
	commands += c.count;
	ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}
