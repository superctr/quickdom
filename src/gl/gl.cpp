// Copyright 2026 Ian Karlsson
// quickdom_gl: the drawing commands drawn with nanovg on OpenGL 2.1. Boxes on whole
// device pixels as the browser keeps them; text glyph by glyph from an atlas, each glyph at its quarter of a device
// pixel and the baseline on a whole one, a colour glyph (an emoji's picture) from an atlas of its own, drawn smooth
// at its size from the pen's whole pixel as WebRender draws it; a canvas's recording under the transform the paint
// gives it.
#include "quickdom/quickdom_gl.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#include "gl/api.h"
#include "gl/resample.h"
#include "nanovg.h"
#define NANOVG_GL2_IMPLEMENTATION
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#pragma GCC diagnostic ignored "-Wsign-compare"
#endif
namespace
{
// set while a frame is drawn over its changed areas alone, whose scissor nanovg would turn off as it flushes
bool keep_scissor = false;
void gl_disable(GLenum cap)
{
	if (cap != GL_SCISSOR_TEST || !keep_scissor)
		glDisable(cap);
}
} // namespace
#define glDisable gl_disable
#include "nanovg_gl.h"
#undef glDisable
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

#include "instance.h"
#include "paint/commands.h"
#include "paint/paint.h"
#include "text/fonts.h"

namespace
{

constexpr int ATLAS = 2048;           // the glyphs' texture, square
constexpr int COLOR_ATLAS = 1024;     // the colour glyphs' texture, square
constexpr size_t GLYPHS = 6000;       // glyphs kept before an atlas starts again
constexpr int MAX_DEPTH = 64;
constexpr float LOD_BIAS = -0.5f;     // a still picture's sampling moved towards its sharper size
constexpr double SETTLE = 120;        // ms a still picture is drawn at one smaller size before its copy at it is made
constexpr size_t COPIES = 2;          // copies kept a picture
constexpr int MADE = 8;               // copies made a picture at most: one drawn at many sizes keeps its mipmaps

//! A glyph in the atlas.
struct GlyphSlot
{
	short x, y, w, h;   //!< in the atlas
	short left, top;    //!< the bitmap's corner from the pen, in device pixels
};

//! A texture of glyphs on shelves, drawn into as they are first asked for and uploaded before they are drawn: one
//! byte a pixel (coverage), or four (a colour glyph's premultiplied RGBA).
struct Atlas
{
	int size = 0, bytes = 1;
	int texture = 0;
	std::vector<uint8_t> pixels;
	int shelf_x = 1, shelf_y = 1, shelf_h = 0;
	int dirty_y0 = 0, dirty_y1 = 0;
	std::unordered_map<uint64_t, GlyphSlot> glyphs;
};

//! A still picture made smaller to the device pixels it is drawn on, drawn there pixel for pixel.
struct Copy
{
	int image = 0;
	int width = 0, height = 0;
	uint64_t used = 0;     //!< the frame it was last drawn in
};

//! A picture of pixels: drawn to the nearest pixel, and smooth (from mipmaps for a still picture, and from a copy at
//! the size it is drawn once that has held).
struct ImageSlot
{
	int nearest = 0, smooth = 0;
	int width = 0, height = 0;
	unsigned texture = 0;  //!< the host's own (qdom_gl_set_texture): both images are it
	std::vector<Copy> copies;
	int made = 0;          //!< copies made of it
};

//! A size a still picture was drawn at without a copy, and since when.
struct Want
{
	int width = 0, height = 0;
	double since = 0;
	bool ready = false;    //!< held long enough: its picture counted changed, the copy begun at the next draw
};

//! A copy being made on a thread of its own, from the picture's pixels as they were.
struct Job
{
	int id = 0;
	uint32_t version = 0;     //!< the picture's count when it was announced
	int width = 0, height = 0;
	std::vector<uint8_t> rgba;
	std::atomic<bool> done { false };
	bool announced = false;   //!< done, and its picture counted changed: taken in at the next draw
	std::thread thread;
};

//! Pixels handed over, uploaded at the next draw (the context may not be current when the library paints).
struct Pending
{
	int width = 0, height = 0;
	std::vector<uint8_t> rgba;
};

//! A region of the page in its pixels (or the framebuffer's), empty while x0 > x1.
struct Bounds
{
	float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
	void add(float x, float y)
	{
		x0 = std::min(x0, x);
		y0 = std::min(y0, y);
		x1 = std::max(x1, x);
		y1 = std::max(y1, y);
	}
	bool empty() const { return !(x1 > x0 && y1 > y0); }
};

//! A command that draws, as retained drawing knows it: what it draws, where and under what (its hash; two alike
//! draw the same pixels), and the framebuffer's pixels it may touch (whole pixels, from the top left).
struct Drawn
{
	uint64_t hash;
	int x0, y0, x1, y1;
	bool empty() const { return x1 <= x0 || y1 <= y0; }
};

//! A frame's commands that draw, in order, and the frame they were drawn for.
struct Frame
{
	std::vector<Drawn> ops;
	double width = -1, height = -1, scale = -1;
	uint64_t paint = 0;              //!< qdom_paint's count when they were painted
	uint32_t fonts = 0;              //!< the fonts' generation they were read with (a face's number may name another)
	const float *data = nullptr;     //!< the commands they were read from
	size_t count = 0;
	bool valid = false;
};

struct State
{
	float x0 = 1, y0 = 1, x1 = 0, y1 = 0;  //!< the clip in the page's pixels, x0 > x1 for none
	bool empty = false;                    //!< the clip covers no area: nothing is drawn
	float alpha = 1;
	float m[6] = { 1, 0, 0, 1, 0, 0 };     //!< the transform: page = m * local (a canvas's)
	bool identity = true;
	int cap = 0, join = 0;                 //!< the last STROKE's, which a STROKE_RECT strokes with too
};

} // namespace

struct qdom_gl
{
	qdom_t *dom = nullptr;
	NVGcontext *vg = nullptr;
	Atlas atlas, colors;
	std::unordered_map<int, ImageSlot> images;
	std::unordered_map<int, Pending> pending;
	std::vector<State> stack;
	float scale = 1;
	std::vector<NVGvertex> verts, color_verts;
	std::vector<qdom::PlacedGlyph> placed;

	// retained drawing: the frame drawn last and the next one, read ahead by qdom_gl_damage
	Frame last, next;
	int retained = -1;               //!< on (1), off (0), not known before the first retained draw (-1)
	bool show = false, check = false;
	unsigned fbo[2] = { 0, 0 }, rb[4] = { 0, 0, 0, 0 };  //!< the frame kept, and a scratch to draw what changed
	int fb_width = 0, fb_height = 0;
	bool kept = false;               //!< the kept framebuffer holds the last frame
	std::unordered_map<uint64_t, Bounds> text_bounds;   //!< a text's pixels by its hash, from the frames before
	uint32_t bounds_fonts = 0;       //!< the fonts' generation and the scale they were measured at
	double bounds_scale = 0;
	std::unordered_map<int, uint32_t> image_versions;   //!< each picture's pixels counted as they are handed over
	std::unordered_map<int, Want> wants;                //!< still pictures drawn smaller without their copy
	std::unique_ptr<Job> job;
	uint64_t frames = 0;
	std::vector<uint8_t> keep;       //!< per command that draws: drawn this time
	uint64_t frames_checked = 0, frames_differ = 0;
};

namespace
{

// ---------------------------------------------------------------- the glyphs

void forget_glyphs(Atlas &a)
{
	a.glyphs.clear();
	std::fill(a.pixels.begin(), a.pixels.end(), 0);
	a.shelf_x = a.shelf_y = 1;
	a.shelf_h = 0;
	a.dirty_y0 = 0;
	a.dirty_y1 = a.size;
}

//! Room for a glyph of a size in an atlas (the atlas started again when full): its corner, or false when it is
//! larger than the atlas.
bool place(Atlas &a, int w, int h, int &x, int &y)
{
	if (w >= a.size - 2 || h >= a.size - 2)
		return false;
	if (a.glyphs.size() >= GLYPHS)
		forget_glyphs(a);
	if (a.shelf_x + w + 1 >= a.size)
	{
		a.shelf_x = 1;
		a.shelf_y += a.shelf_h + 1;
		a.shelf_h = 0;
	}
	if (a.shelf_y + h + 1 >= a.size)
		forget_glyphs(a);
	x = a.shelf_x;
	y = a.shelf_y;
	a.shelf_x += w + 1;
	a.shelf_h = std::max(a.shelf_h, h);
	a.dirty_y0 = std::min(a.dirty_y0, y);
	a.dirty_y1 = std::max(a.dirty_y1, y + h);
	return true;
}

//! The atlas's copy of a glyph at a scale (device pixels a font unit) and a quarter-pixel offset, drawn in if new.
const GlyphSlot &glyph_at(qdom_gl *g, int font, int glyph, float scale, int sub)
{
	Atlas &a = g->atlas;
	const uint64_t size = uint64_t(std::lrint(double(scale) * 65536.0)) & 0xffffffffu;
	const uint64_t key = uint64_t(font & 0xff) << 50 | uint64_t(glyph & 0xffff) << 34 | size << 2 | uint64_t(sub);
	if (auto it = a.glyphs.find(key); it != a.glyphs.end())
		return it->second;
	const qdom::FontSet &fonts = g->dom->dom->fonts;
	const float shift = float(sub) * 0.25f;
	int left, top, w, h, x = 0, y = 0;
	fonts.glyph_box(font, glyph, scale, shift, left, top, w, h);
	if (!place(a, w, h, x, y))
		w = h = 0;
	GlyphSlot s { short(x), short(y), short(w), short(h), short(left), short(top) };
	if (w > 0 && h > 0)
		fonts.glyph_bitmap(font, glyph, scale, shift, a.pixels.data() + size_t(y) * size_t(a.size) + size_t(x), w, h,
			a.size);
	return a.glyphs.emplace(key, s).first->second;
}

//! A colour glyph's picture in the colour atlas, with a border of its edge's pixels around it (as WebRender clamps
//! its samples to the picture), drawn in if new; its size and corner are the picture's (FontSet::ColorGlyph).
const GlyphSlot *color_at(qdom_gl *g, int font, int glyph, float scale, qdom::FontSet::ColorGlyph &cg)
{
	Atlas &a = g->colors;
	const qdom::FontSet &fonts = g->dom->dom->fonts;
	if (!fonts.color_glyph(font, glyph, scale, cg))
		return nullptr;
	// the picture depends on the scale only through its halvings, which its size tells
	const uint64_t key = uint64_t(font & 0xff) << 50 | uint64_t(glyph & 0xffff) << 34 | uint64_t(cg.width & 0xffff) << 17
		| uint64_t(cg.height & 0xffff);
	if (auto it = a.glyphs.find(key); it != a.glyphs.end())
		return &it->second;
	int x, y;
	if (!place(a, cg.width + 2, cg.height + 2, x, y))
		return nullptr;
	// the picture and its border: each row's ends repeated, the first and last rows repeated
	const size_t stride = size_t(a.size) * 4, row = size_t(cg.width) * 4;
	for (int j = -1; j <= cg.height; j++)
	{
		const int sj = std::clamp(j, 0, cg.height - 1);
		const uint8_t *src = cg.rgba + size_t(sj) * row;
		uint8_t *dst = a.pixels.data() + size_t(y + 1 + j) * stride + size_t(x) * 4;
		std::memcpy(dst, src, 4);
		std::memcpy(dst + 4, src, row);
		std::memcpy(dst + 4 + row, src + row - 4, 4);
	}
	GlyphSlot s { short(x + 1), short(y + 1), short(cg.width), short(cg.height), 0, 0 };
	return &a.glyphs.emplace(key, s).first->second;
}

void upload(qdom_gl *g, Atlas &a)
{
	if (a.dirty_y1 <= a.dirty_y0)
		return;
	NVGparams *p = nvgInternalParams(g->vg);
	// nanovg's GL backend updates whole rows from the start of the image
	p->renderUpdateTexture(p->userPtr, a.texture, 0, a.dirty_y0, a.size, a.dirty_y1 - a.dirty_y0, a.pixels.data());
	a.dirty_y0 = a.size;
	a.dirty_y1 = 0;
}

NVGscissor scissor_of(const qdom_gl *g)
{
	const State &c = g->stack.back();
	NVGscissor s;
	std::memset(&s, 0, sizeof(s));
	if (c.x0 > c.x1)
	{
		s.extent[0] = s.extent[1] = -1;
		return s;
	}
	s.xform[0] = s.xform[3] = 1;
	s.xform[4] = (c.x0 + c.x1) / 2;
	s.xform[5] = (c.y0 + c.y1) / 2;
	s.extent[0] = (c.x1 - c.x0) / 2;
	s.extent[1] = (c.y1 - c.y0) / 2;
	return s;
}

//! Triangles of an atlas's texture, in the paint's colour (premultiplied by nanovg).
void draw_triangles(qdom_gl *g, const Atlas &a, NVGcolor color, const std::vector<NVGvertex> &verts, size_t n)
{
	NVGpaint paint;
	std::memset(&paint, 0, sizeof(paint));
	nvgTransformIdentity(paint.xform);
	paint.feather = 1;
	paint.innerColor = paint.outerColor = color;
	paint.image = a.texture;
	NVGcompositeOperationState op = { NVG_ONE, NVG_ONE_MINUS_SRC_ALPHA, NVG_ONE, NVG_ONE_MINUS_SRC_ALPHA };
	NVGscissor sc = scissor_of(g);
	NVGparams *p = nvgInternalParams(g->vg);
	p->renderTriangles(p->userPtr, &paint, op, &sc, verts.data(), int(n), 1.0f / g->scale);
}

void quad(NVGvertex *v, float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1)
{
	v[0] = { x0, y0, u0, v0 };
	v[1] = { x1, y1, u1, v1 };
	v[2] = { x1, y0, u1, v0 };
	v[3] = { x0, y0, u0, v0 };
	v[4] = { x0, y1, u0, v1 };
	v[5] = { x1, y1, u1, v1 };
}

//! A line of text at its baseline, through the transform: its origin mapped, its size scaled. A colour glyph is
//! drawn in its own colours, with the text's alpha (as WebRender draws one), after the others.
void draw_text(qdom_gl *g, float x, float y, int face, float size, float spacing, NVGcolor color, std::string_view s,
	Bounds *measure = nullptr)
{
	const State &st = g->stack.back();
	const float k = std::sqrt(std::fabs(st.m[0] * st.m[3] - st.m[1] * st.m[2]));
	const float ox = st.m[0] * x + st.m[2] * y + st.m[4], oy = st.m[1] * x + st.m[3] * y + st.m[5];
	const float device = g->scale * (k > 0 ? k : 1);
	const qdom::FontSet &fonts = g->dom->dom->fonts;
	g->dom->dom->fonts.layout(qdom::FaceId(face), size * device, spacing * device, s, g->placed);
	if (g->placed.empty())
		return;
	g->verts.resize(g->placed.size() * 6);
	g->color_verts.resize(g->placed.size() * 6);
	// under a turn (an SVG text's rotate) the line is laid out from its origin and each glyph's quad turned about it
	const bool turned = k > 0 && (st.m[1] != 0 || st.m[2] != 0);
	const float co = turned ? st.m[0] / k : 1, si = turned ? st.m[1] / k : 0;
	const float dx = turned ? 0 : ox * g->scale, by = turned ? 0 : std::round(oy * g->scale), inv = 1.0f / g->scale;
	size_t n = 0, nc = 0;
	for (const qdom::PlacedGlyph &pg : g->placed)
	{
		const float pen = dx + pg.x;
		if (fonts.has_color(pg.font))
		{
			// on the pen's whole pixel (no subpixel positions for a bitmap font), at its fractional size
			qdom::FontSet::ColorGlyph cg;
			const GlyphSlot *gs = color_at(g, pg.font, pg.glyph, pg.scale, cg);
			if (!gs)
				continue;
			const float x0 = (std::round(pen) + cg.left * cg.scale) * inv, y0 = (by - cg.top * cg.scale) * inv;
			const float x1 = x0 + float(cg.width) * cg.scale * inv, y1 = y0 + float(cg.height) * cg.scale * inv;
			const float a = float(COLOR_ATLAS);
			quad(&g->color_verts[nc], x0, y0, x1, y1, float(gs->x) / a, float(gs->y) / a, float(gs->x + gs->w) / a,
				float(gs->y + gs->h) / a);
			nc += 6;
			continue;
		}
		const int q = int(std::floor(pen * 4 + 0.5f));
		const int ix = q >> 2, sub = q & 3;
		const GlyphSlot &gs = glyph_at(g, pg.font, pg.glyph, pg.scale, sub);
		if (!gs.w || !gs.h)
			continue;
		const float x0 = float(ix + gs.left) * inv, y0 = (by + float(gs.top)) * inv;
		const float x1 = x0 + float(gs.w) * inv, y1 = y0 + float(gs.h) * inv;
		quad(&g->verts[n], x0, y0, x1, y1, float(gs.x) / ATLAS, float(gs.y) / ATLAS, float(gs.x + gs.w) / ATLAS,
			float(gs.y + gs.h) / ATLAS);
		if (turned)
			for (size_t v = n; v < n + 6; v++)
			{
				const float lx = g->verts[v].x, ly = g->verts[v].y;
				g->verts[v].x = ox + co * lx - si * ly;
				g->verts[v].y = oy + si * lx + co * ly;
			}
		n += 6;
	}
	if (measure)
	{
		for (size_t v = 0; v < n; v++)
			measure->add(g->verts[v].x, g->verts[v].y);
		for (size_t v = 0; v < nc; v++)
			measure->add(g->color_verts[v].x, g->color_verts[v].y);
		return;
	}
	color.a *= st.alpha;
	if (n)
	{
		upload(g, g->atlas);
		draw_triangles(g, g->atlas, color, g->verts, n);
	}
	if (nc)
	{
		upload(g, g->colors);
		draw_triangles(g, g->colors, nvgRGBAf(1, 1, 1, color.a), g->color_verts, nc);
	}
}

// ---------------------------------------------------------------- the pictures of pixels

void take_image(void *ctx, int id, int width, int height, const unsigned char *rgba)
{
	qdom_gl *g = static_cast<qdom_gl *>(ctx);
	g->image_versions[id]++;
	Pending &p = g->pending[id];
	p.width = width;
	p.height = height;
	if (width > 0 && height > 0 && rgba)
		p.rgba.assign(rgba, rgba + size_t(width) * size_t(height) * 4);
	else
		p.rgba.clear();
}

void touch_image(void *ctx, int id)
{
	static_cast<qdom_gl *>(ctx)->image_versions[id]++;
}

//! A picture's images and its copies deleted (a host's texture stays the host's).
void drop(qdom_gl *g, ImageSlot &s)
{
	nvgDeleteImage(g->vg, s.nearest);
	if (s.smooth != s.nearest)
		nvgDeleteImage(g->vg, s.smooth);
	for (const Copy &c : s.copies)
		nvgDeleteImage(g->vg, c.image);
	s.copies.clear();
}

//! A still picture's image given its smaller sizes, each made from the one before with the Lanczos filter, and its
//! sampling between them moved towards the sharper.
void give_mipmaps(qdom_gl *g, int image, int width, int height, const uint8_t *rgba)
{
	GLint bound = 0;
	glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound);
	glBindTexture(GL_TEXTURE_2D, nvglImageHandleGL2(g->vg, image));
	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
	std::vector<uint8_t> level;
	const uint8_t *from = rgba;
	int w = width, h = height, n = 0;
	while (w > 1 || h > 1)
	{
		const int nw = std::max(1, w / 2), nh = std::max(1, h / 2);
		std::vector<uint8_t> next = qdom::resample(from, w, h, nw, nh);
		level.swap(next);
		from = level.data();
		w = nw;
		h = nh;
		glTexImage2D(GL_TEXTURE_2D, ++n, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, from);
	}
	glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, n);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
	glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_LOD_BIAS, LOD_BIAS);
	glBindTexture(GL_TEXTURE_2D, GLuint(bound));
}

void upload_images(qdom_gl *g)
{
	for (auto &[id, p] : g->pending)
	{
		auto it = g->images.find(id);
		g->wants.erase(id);
		if (p.rgba.empty())
		{
			if (it != g->images.end())
			{
				drop(g, it->second);
				g->images.erase(it);
			}
			continue;
		}
		if (it != g->images.end() && it->second.width == p.width && it->second.height == p.height && id >= 0 && !it->second.texture)
		{
			nvgUpdateImage(g->vg, it->second.nearest, p.rgba.data());
			nvgUpdateImage(g->vg, it->second.smooth, p.rgba.data());
			continue;
		}
		if (it != g->images.end())
			drop(g, it->second);
		// a still picture (a negative number) drawn smooth from its smaller sizes at any scale
		ImageSlot s;
		s.width = p.width;
		s.height = p.height;
		s.nearest = nvgCreateImageRGBA(g->vg, p.width, p.height, NVG_IMAGE_NEAREST, p.rgba.data());
		s.smooth = nvgCreateImageRGBA(g->vg, p.width, p.height, 0, p.rgba.data());
		if (id < 0 && s.smooth)
			give_mipmaps(g, s.smooth, p.width, p.height, p.rgba.data());
		g->images[id] = s;
	}
	g->pending.clear();
}

//! The thread making a copy waited for.
void finish_job(qdom_gl *g)
{
	if (g->job && g->job->thread.joinable())
		g->job->thread.join();
	g->job.reset();
}

//! Copies tended without the context: one made since, or a size held long enough to begin one, has its picture
//! counted changed (drawn again, where retained drawing keeps the frame, and so with the context, by make_copies);
//! frames asked for while one is waited for. True when a picture was counted changed.
bool tend_copies(qdom_gl *g)
{
	bool changed = false;
	if (g->job)
	{
		Job &j = *g->job;
		if (!j.announced && j.done.load(std::memory_order_acquire))
		{
			j.announced = true;
			j.version = ++g->image_versions[j.id];
			changed = true;
		}
	}
	else
	{
		const double now = g->dom->dom->now();
		for (auto &[id, w] : g->wants)
			if (!w.ready && now - w.since >= SETTLE)
			{
				w.ready = true;
				g->image_versions[id]++;
				changed = true;
				break;
			}
	}
	if (g->job || !g->wants.empty())
		g->dom->dom->invalidate_paint();
	return changed;
}

//! Copies made with the context: one finished taken in, or the next begun on a thread of its own from the picture's
//! pixels read back.
void make_copies(qdom_gl *g)
{
	if (g->job && g->job->announced)
	{
		Job &j = *g->job;
		j.thread.join();
		auto it = g->images.find(j.id);
		const auto v = g->image_versions.find(j.id);
		if (it != g->images.end() && v != g->image_versions.end() && v->second == j.version)
		{
			ImageSlot &s = it->second;
			const int image = nvgCreateImageRGBA(g->vg, j.width, j.height, NVG_IMAGE_NEAREST, j.rgba.data());
			if (image)
			{
				if (s.copies.size() >= COPIES)
				{
					auto oldest = std::min_element(s.copies.begin(), s.copies.end(),
						[](const Copy &a, const Copy &b) { return a.used < b.used; });
					nvgDeleteImage(g->vg, oldest->image);
					s.copies.erase(oldest);
				}
				s.copies.push_back({ image, j.width, j.height, g->frames });
				s.made++;
			}
		}
		g->job.reset();
	}
	if (g->job)
		return;
	for (auto w = g->wants.begin(); w != g->wants.end(); ++w)
	{
		if (!w->second.ready)
			continue;
		auto it = g->images.find(w->first);
		if (it == g->images.end() || it->second.texture)
		{
			g->wants.erase(w);
			return;
		}
		const ImageSlot &s = it->second;
		auto job = std::make_unique<Job>();
		job->id = w->first;
		job->width = w->second.width;
		job->height = w->second.height;
		std::vector<uint8_t> pixels(size_t(s.width) * size_t(s.height) * 4);
		GLint bound = 0;
		glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound);
		glBindTexture(GL_TEXTURE_2D, nvglImageHandleGL2(g->vg, s.nearest));
		glPixelStorei(GL_PACK_ALIGNMENT, 1);
		glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
		glPixelStorei(GL_PACK_ALIGNMENT, 4);
		glBindTexture(GL_TEXTURE_2D, GLuint(bound));
		Job *jp = job.get();
		job->thread = std::thread([jp, pixels = std::move(pixels), sw = s.width, sh = s.height] {
			jp->rgba = qdom::resample(pixels.data(), sw, sh, jp->width, jp->height);
			jp->done.store(true, std::memory_order_release);
		});
		g->job = std::move(job);
		g->wants.erase(w);
		return;
	}
}

// ---------------------------------------------------------------- a frame

NVGcolor color_at(const float *c)
{
	return nvgRGBAf(c[0] / 255.0f, c[1] / 255.0f, c[2] / 255.0f, c[3]);
}

//! A box's edge on a whole device pixel, as the browser keeps it (the page's own boxes; a canvas's drawing is not).
float snap(const qdom_gl *g, float v)
{
	return g->stack.back().identity ? std::round(v * g->scale) / g->scale : v;
}

//! A box in the page's pixels, and whether it covers no area.
struct Box
{
	float x0, y0, x1, y1;
	bool empty;
};

//! A box of the transform's space (x y w h) as the box it covers in the page, cut to the clip.
Box clipped(const State &s, const float *b)
{
	float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
	for (int k = 0; k < 4; k++)
	{
		const float lx = b[0] + (k & 1 ? b[2] : 0), ly = b[1] + (k & 2 ? b[3] : 0);
		const float px = s.m[0] * lx + s.m[2] * ly + s.m[4], py = s.m[1] * lx + s.m[3] * ly + s.m[5];
		x0 = std::min(x0, px);
		y0 = std::min(y0, py);
		x1 = std::max(x1, px);
		y1 = std::max(y1, py);
	}
	if (s.x0 <= s.x1)
	{
		x0 = std::max(s.x0, x0);
		y0 = std::max(s.y0, y0);
		x1 = std::max(x0, std::min(s.x1, x1));
		y1 = std::max(y0, std::min(s.y1, y1));
	}
	// nanovg's scissor of no width still lets through, faintly, what crosses its line
	return { x0, y0, x1, y1, s.empty || x1 <= x0 || y1 <= y0 };
}

//! A STROKE's caps and joins, which stay for the strokes after it (a STROKE_RECT's too): set where it is left out.
void set_line(qdom_gl *g, int cap, int join)
{
	static const int caps[] = { NVG_BUTT, NVG_ROUND, NVG_SQUARE }, joins[] = { NVG_MITER, NVG_ROUND, NVG_BEVEL };
	nvgLineCap(g->vg, caps[cap % 3]);
	nvgLineJoin(g->vg, joins[join % 3]);
}

//! Whether an op draws, and so is left out under a clip that covers nothing.
bool draws(int op)
{
	switch (op)
	{
	case qdom::op::RECT: case qdom::op::STROKE_RECT: case qdom::op::TEXT: case qdom::op::FILL: case qdom::op::STROKE:
	case qdom::op::IMAGE: case qdom::op::SHADOW: case qdom::op::GRADIENT: return true;
	default: return false;
	}
}

//! nanovg's scissor set to the clip, in the page's pixels whatever the transform.
void apply_clip(qdom_gl *g)
{
	const State &s = g->stack.back();
	float t[6];
	nvgCurrentTransform(g->vg, t);
	nvgResetTransform(g->vg);
	if (s.x0 > s.x1)
		nvgResetScissor(g->vg);
	else
		nvgScissor(g->vg, s.x0, s.y0, s.x1 - s.x0, s.y1 - s.y0);
	nvgTransform(g->vg, t[0], t[1], t[2], t[3], t[4], t[5]);
}

} // namespace

namespace
{
void free_framebuffers(qdom_gl *g);
}

qdom_gl_t *qdom_gl_create(qdom_t *dom)
{
	if (!dom)
		return nullptr;
	if (!qdom_gl_load())
		return nullptr;
	auto *g = new qdom_gl();
	g->dom = dom;
	g->vg = nvgCreateGL2(NVG_ANTIALIAS);
	if (!g->vg)
	{
		delete g;
		return nullptr;
	}
	NVGparams *p = nvgInternalParams(g->vg);
	g->atlas.size = ATLAS;
	g->atlas.pixels.assign(size_t(ATLAS) * ATLAS, 0);
	g->atlas.texture = p->renderCreateTexture(p->userPtr, NVG_TEXTURE_ALPHA, ATLAS, ATLAS, 0, g->atlas.pixels.data());
	// premultiplied, sampled smooth: a colour glyph is drawn at a fractional size
	g->colors.size = COLOR_ATLAS;
	g->colors.bytes = 4;
	g->colors.pixels.assign(size_t(COLOR_ATLAS) * COLOR_ATLAS * 4, 0);
	g->colors.texture = p->renderCreateTexture(p->userPtr, NVG_TEXTURE_RGBA, COLOR_ATLAS, COLOR_ATLAS,
		NVG_IMAGE_PREMULTIPLIED, g->colors.pixels.data());
	g->stack.reserve(MAX_DEPTH);
	auto on = [](const char *name) {
		const char *v = std::getenv(name);
		return v && *v && std::strcmp(v, "0") != 0;
	};
	g->show = on("QDOM_SHOW_DAMAGE");
	g->check = on("QDOM_CHECK_REPAINT");
	dom->sink = take_image;
	dom->touch = touch_image;
	dom->sink_ctx = g;
	// a new context has none of the pictures handed over before
	dom->dom->renew_images();
	return g;
}

void qdom_gl_set_texture(qdom_gl_t *g, int picture, unsigned texture, int width, int height)
{
	if (!g || !picture)
		return;
	auto it = g->images.find(picture);
	if (it != g->images.end() && it->second.texture == texture && it->second.width == width && it->second.height == height)
		return;
	if (it != g->images.end())
	{
		// (a host's texture is not deleted with its image; a picture of the library's own has two)
		drop(g, it->second);
		g->images.erase(it);
	}
	g->pending.erase(picture);
	g->image_versions[picture]++;
	if (!texture || width <= 0 || height <= 0)
		return;
	ImageSlot s;
	s.width = width;
	s.height = height;
	s.texture = texture;
	s.nearest = s.smooth = nvglCreateImageFromHandleGL2(g->vg, texture, width, height, NVG_IMAGE_NODELETE);
	g->images[picture] = s;
}

namespace
{

int texture_left(void *, int)
{
	return 1;
}

//! The renderer freed; with its context current its GL objects too, else they are left to the context's deletion and
//! nanovg's renderer with them.
void release(qdom_gl *g, bool context)
{
	if (!g)
		return;
	if (g->dom && g->dom->sink_ctx == g)
	{
		g->dom->sink = nullptr;
		g->dom->touch = nullptr;
		g->dom->sink_ctx = nullptr;
	}
	finish_job(g);
	if (context)
	{
		for (auto &[id, s] : g->images)
			drop(g, s);
		free_framebuffers(g);
	}
	if (g->check && g->frames_checked)
	{
		char line[160];
		std::snprintf(line, sizeof(line), "quickdom_gl: %llu frames drawn in part checked against them drawn whole, %llu differed",
			static_cast<unsigned long long>(g->frames_checked), static_cast<unsigned long long>(g->frames_differ));
		g->dom->dom->log(line);
	}
	if (!context)
	{
		NVGparams *params = nvgInternalParams(g->vg);
		params->renderDeleteTexture = texture_left;
		params->renderDelete = nullptr;
	}
	nvgDeleteGL2(g->vg);
	delete g;
}

} // namespace

void qdom_gl_destroy(qdom_gl_t *g)
{
	release(g, true);
}

void qdom_gl_abandon(qdom_gl_t *g)
{
	release(g, false);
}

namespace
{

//! The texts of a frame's commands by their numbers.
std::vector<std::string_view> texts_of(const qdom_commands_t *commands)
{
	std::vector<std::string_view> texts;
	for (size_t i = 0, from = 0; i <= commands->texts_size; i++)
		if (i == commands->texts_size || commands->texts[i] == 0)
		{
			if (commands->texts_size)
				texts.emplace_back(commands->texts + from, i - from);
			from = i + 1;
		}
	return texts;
}

//! The commands drawn into the current framebuffer, cleared first where clear says; with keep, only the commands
//! that draw whose entry in it is set.
void draw_commands(qdom_gl *g, const qdom_commands_t *commands, const std::vector<std::string_view> &texts,
	double width, double height, double scale, bool clear, const std::vector<uint8_t> *keep)
{
	g->scale = float(scale);
	glViewport(0, 0, GLsizei(std::lrint(width * scale)), GLsizei(std::lrint(height * scale)));
	if (clear)
	{
		glClearColor(0, 0, 0, 1);
		glClear(GL_COLOR_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
	}
	NVGcontext *vg = g->vg;
	nvgBeginFrame(vg, float(width), float(height), float(scale));
	g->stack.assign(1, State());
	g->frames++;
	const float *c = commands->data;
	const size_t count = commands->count;
	size_t i = 0, k = 0;
	auto need = [&](size_t n) { return i + n <= count; };
	while (i < count)
	{
		const int op = int(c[i++]);
		if (draws(op))
		{
			const bool skip = g->stack.back().empty || (keep && (k >= keep->size() || !(*keep)[k]));
			k++;
			if (skip)
			{
				const size_t n = size_t(qdom::op_length(op));
				if (!need(n))
					goto done;
				if (op == qdom::op::STROKE)
					set_line(g, int(c[i + 1]), int(c[i + 2]));
				i += n;
				continue;
			}
		}
		switch (op)
		{
		case qdom::op::SAVE:
			if (g->stack.size() < MAX_DEPTH)
				g->stack.push_back(g->stack.back());
			nvgSave(vg);
			break;
		case qdom::op::RESTORE:
			if (g->stack.size() > 1)
				g->stack.pop_back();
			nvgRestore(vg);
			break;
		case qdom::op::CLIP:
		{
			if (!need(4))
				goto done;
			State &s = g->stack.back();
			const Box k = clipped(s, c + i);
			s.x0 = k.x0;
			s.y0 = k.y0;
			s.x1 = k.x1;
			s.y1 = k.y1;
			s.empty = k.empty;
			apply_clip(g);
			i += 4;
			break;
		}
		case qdom::op::ALPHA:
			if (!need(1))
				goto done;
			g->stack.back().alpha *= c[i++];
			nvgGlobalAlpha(vg, g->stack.back().alpha);
			break;
		case qdom::op::RECT:
		{
			if (!need(12))
				goto done;
			const float x0 = snap(g, c[i]), y0 = snap(g, c[i + 1]);
			const float x1 = snap(g, c[i] + c[i + 2]), y1 = snap(g, c[i + 1] + c[i + 3]);
			if (x1 > x0 && y1 > y0)
			{
				nvgBeginPath(vg);
				nvgRoundedRectVarying(vg, x0, y0, x1 - x0, y1 - y0, c[i + 4], c[i + 5], c[i + 6], c[i + 7]);
				nvgFillColor(vg, color_at(c + i + 8));
				nvgFill(vg);
			}
			i += 12;
			break;
		}
		case qdom::op::STROKE_RECT:
		{
			if (!need(13))
				goto done;
			// the border's outer edges on whole pixels, the line along its middle
			const float w = c[i + 8], h2 = w / 2;
			const float x0 = snap(g, c[i] - h2) + h2, y0 = snap(g, c[i + 1] - h2) + h2;
			const float x1 = snap(g, c[i] + c[i + 2] + h2) - h2, y1 = snap(g, c[i + 1] + c[i + 3] + h2) - h2;
			nvgBeginPath(vg);
			nvgRoundedRectVarying(vg, x0, y0, std::max(0.0f, x1 - x0), std::max(0.0f, y1 - y0), c[i + 4], c[i + 5],
				c[i + 6], c[i + 7]);
			nvgStrokeWidth(vg, w);
			nvgStrokeColor(vg, color_at(c + i + 9));
			nvgStroke(vg);
			i += 13;
			break;
		}
		case qdom::op::TEXT:
		{
			if (!need(10))
				goto done;
			const size_t t = size_t(c[i + 9]);
			if (t < texts.size())
				draw_text(g, c[i], c[i + 1], int(c[i + 2]), c[i + 3], c[i + 4], color_at(c + i + 5), texts[t]);
			i += 10;
			break;
		}
		case qdom::op::BEGIN:
			nvgBeginPath(vg);
			break;
		case qdom::op::MOVE:
			if (!need(2))
				goto done;
			nvgMoveTo(vg, c[i], c[i + 1]);
			i += 2;
			break;
		case qdom::op::LINE:
			if (!need(2))
				goto done;
			nvgLineTo(vg, c[i], c[i + 1]);
			i += 2;
			break;
		case qdom::op::BEZIER:
			if (!need(6))
				goto done;
			nvgBezierTo(vg, c[i], c[i + 1], c[i + 2], c[i + 3], c[i + 4], c[i + 5]);
			i += 6;
			break;
		case qdom::op::CLOSE:
			nvgClosePath(vg);
			break;
		case qdom::op::FILL:
			if (!need(4))
				goto done;
			nvgPathWinding(vg, NVG_SOLID);
			nvgFillColor(vg, color_at(c + i));
			nvgFill(vg);
			i += 4;
			break;
		case qdom::op::STROKE:
		{
			if (!need(7))
				goto done;
			nvgStrokeWidth(vg, c[i]);
			set_line(g, int(c[i + 1]), int(c[i + 2]));
			nvgStrokeColor(vg, color_at(c + i + 3));
			nvgStroke(vg);
			i += 7;
			break;
		}
		case qdom::op::IMAGE:
		{
			if (!need(6))
				goto done;
			const int id = int(c[i]);
			auto it = g->images.find(id);
			if (it != g->images.end())
			{
				ImageSlot &sl = it->second;
				const bool smooth = c[i + 5] != 0;
				int im = smooth ? sl.smooth : sl.nearest;
				float x = c[i + 1], y = c[i + 2], w = c[i + 3], h = c[i + 4];
				// a still picture drawn smaller, without a turn: from its copy at the device pixels it covers once
				// there is one, else asked for
				const State &st = g->stack.back();
				if (smooth && id < 0 && !sl.texture && st.m[1] == 0 && st.m[2] == 0 && st.m[0] > 0 && st.m[3] > 0)
				{
					const float sc = g->scale;
					// (its size from its own, not from its rounded edges: the same wherever it is drawn)
					const int dw = int(std::lrint(st.m[0] * w * sc)), dh = int(std::lrint(st.m[3] * h * sc));
					const float x0 = std::round((st.m[0] * x + st.m[4]) * sc), x1 = x0 + float(dw);
					const float y0 = std::round((st.m[3] * y + st.m[5]) * sc), y1 = y0 + float(dh);
					if (dw > 0 && dh > 0 && dw <= sl.width && dh <= sl.height && (dw < sl.width || dh < sl.height))
					{
						auto cp = std::find_if(sl.copies.begin(), sl.copies.end(),
							[&](const Copy &k) { return k.width == dw && k.height == dh; });
						if (cp != sl.copies.end())
						{
							cp->used = g->frames;
							im = cp->image;
							g->wants.erase(id);
							x = (x0 / sc - st.m[4]) / st.m[0];
							w = (x1 - x0) / sc / st.m[0];
							y = (y0 / sc - st.m[5]) / st.m[3];
							h = (y1 - y0) / sc / st.m[3];
						}
						else if (sl.made < MADE)
						{
							Want &wt = g->wants[id];
							if (wt.width != dw || wt.height != dh)
								wt = { dw, dh, g->dom->dom->now(), false };
						}
					}
				}
				NVGpaint p = nvgImagePattern(vg, x, y, w, h, 0, im, 1);
				nvgBeginPath(vg);
				nvgRect(vg, x, y, w, h);
				nvgFillPaint(vg, p);
				nvgFill(vg);
			}
			i += 6;
			break;
		}
		case qdom::op::SHADOW:
		{
			if (!need(10))
				goto done;
			const float x = c[i], y = c[i + 1], w = c[i + 2], h = c[i + 3], r = c[i + 4], blur = c[i + 5];
			NVGcolor in = color_at(c + i + 6), out = in;
			out.a = 0;
			NVGpaint p = nvgBoxGradient(vg, x, y, w, h, r, std::max(1.0f, blur), in, out);
			nvgBeginPath(vg);
			nvgRect(vg, x - blur, y - blur, w + 2 * blur, h + 2 * blur);
			nvgFillPaint(vg, p);
			nvgFill(vg);
			i += 10;
			break;
		}
		case qdom::op::GRADIENT:
		{
			// a box's rounded shape filled with a gradient within a band: linear from one point to another, or
			// radial from a centre between two radii
			if (!need(25))
				goto done;
			const float *b = c + i + 8;
			// its band outside the clip: nanovg's scissor of the two would be a line
			if (clipped(g->stack.back(), b).empty)
			{
				i += 25;
				break;
			}
			const NVGcolor c0 = color_at(c + i + 17), c1 = color_at(c + i + 21);
			const NVGpaint p = b[4] != 0 ? nvgRadialGradient(vg, b[5], b[6], b[7], std::max(b[8], b[7] + 0.5f), c0, c1)
			                             : nvgLinearGradient(vg, b[5], b[6], b[7], b[8], c0, c1);
			nvgSave(vg);
			nvgIntersectScissor(vg, b[0], b[1], b[2], b[3]);
			nvgBeginPath(vg);
			nvgRoundedRectVarying(vg, c[i], c[i + 1], c[i + 2], c[i + 3], c[i + 4], c[i + 5], c[i + 6], c[i + 7]);
			nvgFillPaint(vg, p);
			nvgFill(vg);
			nvgRestore(vg);
			i += 25;
			break;
		}
		case qdom::op::TRANSFORM:
		{
			// a canvas's pixels to the page: after what is there
			if (!need(6))
				goto done;
			State &s = g->stack.back();
			const float a = c[i], b = c[i + 1], cc = c[i + 2], d = c[i + 3], e = c[i + 4], f = c[i + 5];
			const float m[6] = { s.m[0] * a + s.m[2] * b, s.m[1] * a + s.m[3] * b, s.m[0] * cc + s.m[2] * d,
				s.m[1] * cc + s.m[3] * d, s.m[0] * e + s.m[2] * f + s.m[4], s.m[1] * e + s.m[3] * f + s.m[5] };
			std::memcpy(s.m, m, sizeof(m));
			s.identity = m[0] == 1 && m[1] == 0 && m[2] == 0 && m[3] == 1 && m[4] == 0 && m[5] == 0;
			nvgTransform(vg, a, b, cc, d, e, f);
			i += 6;
			break;
		}
		case qdom::op::CLEAR:
			// a canvas's partial clear needs a framebuffer of its own: not drawn (design.md §9)
			if (!need(4))
				goto done;
			i += 4;
			break;
		default:
			goto done;
		}
	}
done:
	nvgEndFrame(vg);
}

} // namespace

void qdom_gl_draw(qdom_gl_t *g, const qdom_commands_t *commands, double width, double height, double scale)
{
	if (!g || !commands)
		return;
	upload_images(g);
	tend_copies(g);
	make_copies(g);
	draw_commands(g, commands, texts_of(commands), width, height, scale, true, nullptr);
}

// ---------------------------------------------------------------- retained drawing

namespace
{

constexpr uint64_t SEED = 0xcbf29ce484222325ull;
constexpr float MARGIN = 2;          // device pixels around a command's shape: its edges' smoothing, their snapping
// how far nanovg may push a path's outline out from a point: a join's offset is the mean of its two edges' normals
// over its squared length, that at most 600 times the mean, so at most sqrt(600) times the offset
constexpr float SPIKE = 24.5f;

uint64_t mix(uint64_t h, uint32_t v)
{
	h ^= v;
	h *= 0x100000001b3ull;
	return h;
}

uint64_t mixf(uint64_t h, float v)
{
	uint32_t u;
	std::memcpy(&u, &v, sizeof(u));
	return mix(h, u);
}

uint64_t finish(uint64_t h)
{
	h ^= h >> 33;
	h *= 0xff51afd7ed558ccdull;
	h ^= h >> 33;
	h *= 0xc4ceb9fe1a85ec53ull;
	h ^= h >> 33;
	return h | 1;
}

//! How far a length of the transform's space reaches in the page at most.
float reach(const State &s)
{
	return std::max(std::fabs(s.m[0]) + std::fabs(s.m[2]), std::fabs(s.m[1]) + std::fabs(s.m[3]));
}

void add_point(Bounds &b, const State &s, float x, float y)
{
	b.add(s.m[0] * x + s.m[2] * y + s.m[4], s.m[1] * x + s.m[3] * y + s.m[5]);
}

void add_rect(Bounds &b, const State &s, float x, float y, float w, float h)
{
	add_point(b, s, x, y);
	add_point(b, s, x + w, y);
	add_point(b, s, x, y + h);
	add_point(b, s, x + w, y + h);
}

//! A frame's commands that draw, read without drawing: what each draws (its hash) and the framebuffer's pixels it
//! may touch, cut to its clip and the framebuffer.
void read_frame(qdom_gl *g, const qdom_commands_t *commands, double width, double height, double scale, Frame &f)
{
	const std::vector<std::string_view> texts = texts_of(commands);
	f.ops.clear();
	f.width = width;
	f.height = height;
	f.scale = scale;
	f.paint = g->dom->paints;
	f.fonts = g->dom->dom->fonts_generation();
	// a text's measures hold for the faces and the scale they were taken with
	if (f.fonts != g->bounds_fonts || scale != g->bounds_scale)
	{
		g->text_bounds.clear();
		g->bounds_fonts = f.fonts;
		g->bounds_scale = scale;
	}
	f.data = commands->data;
	f.count = commands->count;
	f.valid = true;
	g->scale = float(scale);
	g->stack.assign(1, State());
	std::unordered_map<uint64_t, Bounds> text_bounds;
	const float sc = float(scale), fw = float(std::lrint(width * scale)), fh = float(std::lrint(height * scale));
	const float *c = commands->data;
	const size_t count = commands->count;
	uint64_t path = SEED;
	Bounds path_bounds;
	size_t i = 0;
	while (i < count)
	{
		const int op = int(c[i++]);
		const size_t n = size_t(qdom::op_length(op));
		if (n > count - i)
			break;
		const float *a = c + i;
		State &s = g->stack.back();
		if (draws(op))
		{
			i += n;
			if (op == qdom::op::STROKE)
			{
				// (its line's ends and corners stay for the strokes after it, drawn or not)
				s.cap = int(a[1]);
				s.join = int(a[2]);
			}
			if (s.empty)
			{
				f.ops.push_back({ 0, 0, 0, 0, 0 });
				continue;
			}
			// (a text by its characters, not by its number, which the texts before it change)
			uint64_t h = mix(SEED, uint32_t(op));
			for (size_t k = 0; k < (op == qdom::op::TEXT ? n - 1 : n); k++)
				h = mixf(h, a[k]);
			for (float v : { s.x0, s.y0, s.x1, s.y1, s.alpha, s.m[0], s.m[1], s.m[2], s.m[3], s.m[4], s.m[5] })
				h = mixf(h, v);
			Bounds b;
			float spread = 0;   // in the page's pixels, beyond the shape
			switch (op)
			{
			case qdom::op::RECT:
				add_rect(b, s, a[0], a[1], a[2], a[3]);
				break;
			case qdom::op::STROKE_RECT:
				h = mix(mix(h, uint32_t(s.cap % 3)), uint32_t(s.join % 3));
				add_rect(b, s, a[0], a[1], a[2], a[3]);
				spread = a[8] / 2 * reach(s);
				break;
			case qdom::op::TEXT:
			{
				const size_t t = size_t(a[9]);
				const std::string_view str = t < texts.size() ? texts[t] : std::string_view();
				for (char ch : str)
					h = mix(h, uint8_t(ch));
				h = mix(h, uint32_t(str.size()));
				h = finish(h);
				if (auto it = g->text_bounds.find(h); it != g->text_bounds.end())
					b = it->second;
				else
					draw_text(g, a[0], a[1], int(a[2]), a[3], a[4], NVGcolor {}, str, &b);
				text_bounds[h] = b;
				break;
			}
			case qdom::op::FILL:
				h = mix(mix(h, uint32_t(path)), uint32_t(path >> 32));
				b = path_bounds;
				// its smoothed edge, half a pixel out from each point
				spread = SPIKE * 0.5f / float(scale);
				break;
			case qdom::op::STROKE:
				// half its width (a pixel at the least) and half a pixel out, from each point
				h = mix(mix(h, uint32_t(path)), uint32_t(path >> 32));
				b = path_bounds;
				spread = SPIKE * (std::max(a[0] * reach(s), 1 / float(scale)) / 2 + 0.5f / float(scale));
				break;
			case qdom::op::IMAGE:
			{
				const auto it = g->image_versions.find(int(a[0]));
				h = mix(h, it == g->image_versions.end() ? 0 : it->second);
				add_rect(b, s, a[1], a[2], a[3], a[4]);
				break;
			}
			case qdom::op::SHADOW:
				add_rect(b, s, a[0] - a[5], a[1] - a[5], a[2] + 2 * a[5], a[3] + 2 * a[5]);
				break;
			case qdom::op::GRADIENT:
				add_rect(b, s, a[0], a[1], a[2], a[3]);
				break;
			default:
				break;
			}
			Drawn d { finish(h), 0, 0, 0, 0 };
			// (a path's points may lie on a line, and its outline still have an area)
			if (!b.empty() || (spread > 0 && b.x1 >= b.x0 && b.y1 >= b.y0))
			{
				float x0 = (b.x0 - spread) * sc - MARGIN, y0 = (b.y0 - spread) * sc - MARGIN;
				float x1 = (b.x1 + spread) * sc + MARGIN, y1 = (b.y1 + spread) * sc + MARGIN;
				if (s.x0 <= s.x1)
				{
					// nanovg's scissor smooths its edges over a pixel
					x0 = std::max(x0, s.x0 * sc - 1);
					y0 = std::max(y0, s.y0 * sc - 1);
					x1 = std::min(x1, s.x1 * sc + 1);
					y1 = std::min(y1, s.y1 * sc + 1);
				}
				d.x0 = int(std::floor(std::max(x0, 0.0f)));
				d.y0 = int(std::floor(std::max(y0, 0.0f)));
				d.x1 = int(std::ceil(std::min(x1, fw)));
				d.y1 = int(std::ceil(std::min(y1, fh)));
			}
			f.ops.push_back(d);
			continue;
		}
		switch (op)
		{
		case qdom::op::SAVE:
			if (g->stack.size() < MAX_DEPTH)
				g->stack.push_back(s);
			break;
		case qdom::op::RESTORE:
			if (g->stack.size() > 1)
				g->stack.pop_back();
			break;
		case qdom::op::CLIP:
		{
			const Box k = clipped(s, a);
			s.x0 = k.x0;
			s.y0 = k.y0;
			s.x1 = k.x1;
			s.y1 = k.y1;
			s.empty = k.empty;
			break;
		}
		case qdom::op::ALPHA:
			s.alpha *= a[0];
			break;
		case qdom::op::TRANSFORM:
		{
			const float m[6] = { s.m[0] * a[0] + s.m[2] * a[1], s.m[1] * a[0] + s.m[3] * a[1], s.m[0] * a[2] + s.m[2] * a[3],
				s.m[1] * a[2] + s.m[3] * a[3], s.m[0] * a[4] + s.m[2] * a[5] + s.m[4], s.m[1] * a[4] + s.m[3] * a[5] + s.m[5] };
			std::memcpy(s.m, m, sizeof(m));
			s.identity = m[0] == 1 && m[1] == 0 && m[2] == 0 && m[3] == 1 && m[4] == 0 && m[5] == 0;
			break;
		}
		case qdom::op::BEGIN:
			path = SEED;
			path_bounds = Bounds();
			break;
		case qdom::op::MOVE:
		case qdom::op::LINE:
		case qdom::op::BEZIER:
		case qdom::op::CLOSE:
			// the path's points as nanovg keeps them, through the transform at the time
			path = mix(path, uint32_t(op));
			for (size_t k = 0; k + 1 < n; k += 2)
			{
				const float px = s.m[0] * a[k] + s.m[2] * a[k + 1] + s.m[4], py = s.m[1] * a[k] + s.m[3] * a[k + 1] + s.m[5];
				path = mixf(mixf(path, px), py);
				path_bounds.add(px, py);
			}
			break;
		default:
			break;
		}
		i += n;
	}
	g->text_bounds.swap(text_bounds);
}

struct Rect
{
	int x0, y0, x1, y1;
	int64_t area() const { return int64_t(x1 - x0) * int64_t(y1 - y0); }
};

Rect joined(const Rect &a, const Rect &b)
{
	return { std::min(a.x0, b.x0), std::min(a.y0, b.y0), std::max(a.x1, b.x1), std::max(a.y1, b.y1) };
}

//! The rectangles of what changed: each command's pixels joined into a few rectangles, those that touch or nearly
//! do merged, then the pairs whose merging adds least until there are few enough.
class Damage
{
public:
	void add(const Drawn &d)
	{
		if (d.empty())
			return;
		Rect r { d.x0, d.y0, d.x1, d.y1 };
		for (size_t k = 0; k < rects.size();)
		{
			const Rect &e = rects[k];
			const bool touches = r.x0 <= e.x1 + GAP && e.x0 <= r.x1 + GAP && r.y0 <= e.y1 + GAP && e.y0 <= r.y1 + GAP;
			if (touches || joined(r, e).area() <= e.area() + r.area())
			{
				r = joined(r, e);
				rects.erase(rects.begin() + std::ptrdiff_t(k));
				k = 0;
				continue;
			}
			k++;
		}
		rects.push_back(r);
		if (rects.size() > 4 * QDOM_GL_DAMAGE_MAX)
			reduce(QDOM_GL_DAMAGE_MAX);
	}
	void reduce(size_t most)
	{
		while (rects.size() > most)
		{
			size_t best_a = 0, best_b = 1;
			int64_t best = INT64_MAX;
			for (size_t a = 0; a < rects.size(); a++)
				for (size_t b = a + 1; b < rects.size(); b++)
				{
					const int64_t added = joined(rects[a], rects[b]).area() - rects[a].area() - rects[b].area();
					if (added < best)
					{
						best = added;
						best_a = a;
						best_b = b;
					}
				}
			rects[best_a] = joined(rects[best_a], rects[best_b]);
			rects.erase(rects.begin() + std::ptrdiff_t(best_b));
		}
	}
	std::vector<Rect> rects;

private:
	static constexpr int GAP = 16;
};

//! The commands of one frame matched with those of another in order, alike with alike (the same hash): what is
//! left over on either side changed, and its pixels are the damage. Where a command's pixels lie outside the damage,
//! every command that touches them is matched in both frames and in the same order, so they come out the same.
void diff(const std::vector<Drawn> &was, const std::vector<Drawn> &now, Damage &damage)
{
	size_t i = 0, j = 0, ea = was.size(), eb = now.size();
	while (i < ea && j < eb && was[i].hash == now[j].hash)
		i++, j++;
	while (ea > i && eb > j && was[ea - 1].hash == now[eb - 1].hash)
		ea--, eb--;
	// where a hash is next found, near by a look ahead, farther by an index of the rest
	using Index = std::unordered_map<uint64_t, std::vector<uint32_t>>;
	Index index_was, index_now;
	bool indexed = false;
	constexpr size_t AHEAD = 32;
	auto find = [&](const std::vector<Drawn> &v, const Index &index, size_t from, size_t end, uint64_t h) -> size_t {
		for (size_t k = from; k < end && k < from + AHEAD; k++)
			if (v[k].hash == h)
				return k;
		if (end - from <= AHEAD)
			return SIZE_MAX;
		if (!indexed)
		{
			for (size_t k = i; k < ea; k++)
				index_was[was[k].hash].push_back(uint32_t(k));
			for (size_t k = j; k < eb; k++)
				index_now[now[k].hash].push_back(uint32_t(k));
			indexed = true;
		}
		const auto it = index.find(h);
		if (it == index.end())
			return SIZE_MAX;
		const auto at = std::lower_bound(it->second.begin(), it->second.end(), uint32_t(from));
		return at != it->second.end() && *at < end ? *at : SIZE_MAX;
	};
	while (i < ea && j < eb)
	{
		if (was[i].hash == now[j].hash)
		{
			i++, j++;
			continue;
		}
		const size_t a = find(now, index_now, j, eb, was[i].hash), b = find(was, index_was, i, ea, now[j].hash);
		if (a == SIZE_MAX && b == SIZE_MAX)
		{
			damage.add(was[i++]);
			damage.add(now[j++]);
		}
		else if (b == SIZE_MAX || (a != SIZE_MAX && a - j <= b - i))
			while (j < a)
				damage.add(now[j++]);
		else
			while (i < b)
				damage.add(was[i++]);
	}
	while (i < ea)
		damage.add(was[i++]);
	while (j < eb)
		damage.add(now[j++]);
}

bool same_frame(const Frame &f, const qdom_t *dom, const qdom_commands_t *commands, double width, double height, double scale)
{
	return f.valid && f.paint == dom->paints && f.data == commands->data && f.count == commands->count && f.width == width
		&& f.height == height && f.scale == scale;
}

//! What changed since the frame drawn last, into rects; -1 for everything.
int damage_of(qdom_gl *g, std::vector<Rect> &rects)
{
	const Frame &was = g->last, &now = g->next;
	if (g->retained != 1 || !g->kept || !was.valid || was.width != now.width || was.height != now.height
		|| was.scale != now.scale || was.fonts != now.fonts)
		return -1;
	Damage d;
	diff(was.ops, now.ops, d);
	d.reduce(QDOM_GL_DAMAGE_MAX);
	int64_t area = 0;
	for (const Rect &r : d.rects)
		area += r.area();
	const int64_t all = int64_t(std::lrint(now.width * now.scale)) * int64_t(std::lrint(now.height * now.scale));
	if (area * 2 > all)
		return -1;
	rects = std::move(d.rects);
	return int(rects.size());
}

//! Whether the context copies between framebuffers (glBlitFramebuffer: GL 3.0 or ARB_framebuffer_object).
bool can_blit()
{
#if defined(_WIN32)
	if (!glBlitFramebuffer)
		return false;
#endif
	const char *version = reinterpret_cast<const char *>(glGetString(GL_VERSION));
	if (version && std::atoi(version) >= 3)
		return true;
	const char *ext = reinterpret_cast<const char *>(glGetString(GL_EXTENSIONS));
	return ext && std::strstr(ext, "GL_ARB_framebuffer_object");
}

void free_framebuffers(qdom_gl *g)
{
	if (g->fbo[0])
	{
		glDeleteFramebuffers(2, g->fbo);
		glDeleteRenderbuffers(4, g->rb);
	}
	g->fbo[0] = g->fbo[1] = 0;
	std::fill(std::begin(g->rb), std::end(g->rb), 0u);
	g->fb_width = g->fb_height = 0;
	g->kept = false;
}

//! The kept framebuffer and the scratch at a size (made again when it changes); false when the context cannot.
bool framebuffers(qdom_gl *g, int width, int height)
{
	if (g->fbo[0] && g->fb_width == width && g->fb_height == height)
		return true;
	free_framebuffers(g);
	glGenFramebuffers(2, g->fbo);
	glGenRenderbuffers(4, g->rb);
	bool ok = true;
	for (int k = 0; k < 2; k++)
	{
		glBindFramebuffer(GL_FRAMEBUFFER, g->fbo[k]);
		glBindRenderbuffer(GL_RENDERBUFFER, g->rb[2 * k]);
		glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, width, height);
		glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, g->rb[2 * k]);
		glBindRenderbuffer(GL_RENDERBUFFER, g->rb[2 * k + 1]);
		glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, width, height);
		glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, g->rb[2 * k + 1]);
		ok = ok && glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
	}
	glBindRenderbuffer(GL_RENDERBUFFER, 0);
	if (!ok)
	{
		free_framebuffers(g);
		return false;
	}
	g->fb_width = width;
	g->fb_height = height;
	// the scratch's stencil starts clear; nanovg leaves it so
	glBindFramebuffer(GL_FRAMEBUFFER, g->fbo[1]);
	glViewport(0, 0, width, height);
	glClearColor(0, 0, 0, 1);
	glClearStencil(0);
	glClear(GL_COLOR_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
	return true;
}

//! A rectangle of one framebuffer copied into the same place of another (GL's rows from the bottom).
void copy_rect(const qdom_gl *g, unsigned from, unsigned to, const Rect &r)
{
	glBindFramebuffer(GL_READ_FRAMEBUFFER, from);
	glBindFramebuffer(GL_DRAW_FRAMEBUFFER, to);
	const int y0 = g->fb_height - r.y1, y1 = g->fb_height - r.y0;
	glBlitFramebuffer(r.x0, y0, r.x1, y1, r.x0, y0, r.x1, y1, GL_COLOR_BUFFER_BIT, GL_NEAREST);
}

std::vector<uint8_t> read_pixels(unsigned fbo, int width, int height)
{
	std::vector<uint8_t> px(size_t(width) * size_t(height) * 4);
	glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo);
	glPixelStorei(GL_PACK_ALIGNMENT, 1);
	glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
	return px;
}

//! QDOM_CHECK_REPAINT: the frame drawn whole into the scratch and compared with the one kept.
void check_frame(qdom_gl *g, const qdom_commands_t *commands, const std::vector<std::string_view> &texts, double width,
	double height, double scale)
{
	glBindFramebuffer(GL_FRAMEBUFFER, g->fbo[1]);
	draw_commands(g, commands, texts, width, height, scale, true, nullptr);
	const int w = g->fb_width, h = g->fb_height;
	const std::vector<uint8_t> whole = read_pixels(g->fbo[1], w, h), kept = read_pixels(g->fbo[0], w, h);
	g->frames_checked++;
	size_t differ = 0;
	Rect where { w, h, 0, 0 };
	const size_t row = size_t(w) * 4;
	for (int y = 0; y < h; y++)
	{
		if (std::memcmp(&whole[size_t(y) * row], &kept[size_t(y) * row], row) == 0)
			continue;
		for (int x = 0; x < w; x++)
		{
			const size_t at = size_t(y) * row + size_t(x) * 4;
			if (std::memcmp(&whole[at], &kept[at], 3) == 0)
				continue;
			differ++;
			where = joined(where, { x, h - 1 - y, x + 1, h - y });
		}
	}
	if (!differ)
		return;
	g->frames_differ++;
	char line[200];
	std::snprintf(line, sizeof(line),
		"Error: a frame drawn in part differs from it drawn whole: %zu pixels, within x %d to %d, y %d to %d", differ,
		where.x0, where.x1, where.y0, where.y1);
	g->dom->dom->log(line);
}

} // namespace

int qdom_gl_damage(qdom_gl_t *g, const qdom_commands_t *commands, double width, double height, double scale,
	qdom_gl_rect_t rects[QDOM_GL_DAMAGE_MAX])
{
	if (!g || !commands || g->retained != 1)
		return -1;
	if (tend_copies(g))
		g->next.valid = false;
	if (!same_frame(g->next, g->dom, commands, width, height, scale))
		read_frame(g, commands, width, height, scale, g->next);
	std::vector<Rect> found;
	const int n = damage_of(g, found);
	for (int k = 0; k < n; k++)
		rects[k] = { found[size_t(k)].x0, found[size_t(k)].y0, found[size_t(k)].x1 - found[size_t(k)].x0,
			found[size_t(k)].y1 - found[size_t(k)].y0 };
	return n;
}

bool qdom_gl_retained(const qdom_gl_t *g)
{
	return g && g->retained == 1;
}

void qdom_gl_draw_retained(qdom_gl_t *g, const qdom_commands_t *commands, double width, double height, double scale)
{
	if (!g || !commands)
		return;
	if (g->retained < 0)
	{
		const char *full = std::getenv("QDOM_FULL_REPAINT");
		g->retained = (full && *full && std::strcmp(full, "0")) || !can_blit() ? 0 : 1;
	}
	const int fw = int(std::lrint(width * scale)), fh = int(std::lrint(height * scale));
	GLint target_draw = 0, target_read = 0;
	glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &target_draw);
	glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &target_read);
	// (a frame of no size, or framebuffers the context would not make this time, drawn whole: tried again next time)
	const bool kept = g->retained == 1 && fw > 0 && fh > 0 && framebuffers(g, fw, fh);
	if (!kept)
	{
		g->kept = false;
		glBindFramebuffer(GL_DRAW_FRAMEBUFFER, GLuint(target_draw));
		glBindFramebuffer(GL_READ_FRAMEBUFFER, GLuint(target_read));
		qdom_gl_draw(g, commands, width, height, scale);
		return;
	}
	upload_images(g);
	if (tend_copies(g))
		g->next.valid = false;
	make_copies(g);
	const std::vector<std::string_view> texts = texts_of(commands);
	if (!same_frame(g->next, g->dom, commands, width, height, scale))
		read_frame(g, commands, width, height, scale, g->next);
	std::vector<Rect> rects;
	const int n = damage_of(g, rects);
	if (n < 0)
	{
		glBindFramebuffer(GL_FRAMEBUFFER, g->fbo[0]);
		draw_commands(g, commands, texts, width, height, scale, true, nullptr);
		rects.assign(1, { 0, 0, fw, fh });
	}
	else if (n > 0)
	{
		// each damaged rectangle cleared in the scratch and what crosses it drawn there, clipped to it (a software
		// renderer's cost is the pixels it fills, and a large box under a small change would otherwise be filled
		// whole), then copied into the frame kept
		glBindFramebuffer(GL_FRAMEBUFFER, g->fbo[1]);
		glViewport(0, 0, fw, fh);
		glClearColor(0, 0, 0, 1);
		glClearStencil(0);
		keep_scissor = true;
		glEnable(GL_SCISSOR_TEST);
		for (const Rect &r : rects)
		{
			g->keep.assign(g->next.ops.size(), 0);
			for (size_t k = 0; k < g->next.ops.size(); k++)
			{
				const Drawn &d = g->next.ops[k];
				g->keep[k] = !d.empty() && d.x0 < r.x1 && r.x0 < d.x1 && d.y0 < r.y1 && r.y0 < d.y1;
			}
			glScissor(r.x0, fh - r.y1, r.x1 - r.x0, r.y1 - r.y0);
			glClear(GL_COLOR_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
			draw_commands(g, commands, texts, width, height, scale, false, &g->keep);
		}
		keep_scissor = false;
		glDisable(GL_SCISSOR_TEST);
		for (const Rect &r : rects)
			copy_rect(g, g->fbo[1], g->fbo[0], r);
	}
	g->kept = true;
	std::swap(g->last, g->next);
	g->next.valid = false;
	if (g->check && n != -1)
		check_frame(g, commands, texts, width, height, scale);
	// the whole frame into the host's framebuffer
	glDisable(GL_SCISSOR_TEST);
	copy_rect(g, g->fbo[0], GLuint(target_draw), { 0, 0, fw, fh });
	glBindFramebuffer(GL_DRAW_FRAMEBUFFER, GLuint(target_draw));
	glBindFramebuffer(GL_READ_FRAMEBUFFER, GLuint(target_read));
	if (g->show && n != 0)
	{
		glViewport(0, 0, fw, fh);
		NVGcontext *vg = g->vg;
		nvgBeginFrame(vg, float(width), float(height), float(scale));
		for (const Rect &r : rects)
		{
			nvgBeginPath(vg);
			nvgRect(vg, float(r.x0 / scale), float(r.y0 / scale), float((r.x1 - r.x0) / scale), float((r.y1 - r.y0) / scale));
			nvgFillColor(vg, n < 0 ? nvgRGBAf(1, 0.3f, 0, 0.18f) : nvgRGBAf(1, 0, 1, 0.3f));
			nvgFill(vg);
		}
		nvgEndFrame(vg);
	}
}
