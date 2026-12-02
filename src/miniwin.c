/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SONORA mini widget: a frameless, always-on-top, per-pixel-alpha window drawn with GDI+ on its own thread.
   It never takes focus (WS_EX_NOACTIVATE), so clicking it doesn't pull you out of a game. It redraws at 30 fps
   only while music plays or something animates; otherwise it idles. */
#define UNICODE
#define _UNICODE
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include <windows.h>
#include <windowsx.h>
#include <objidl.h>
#include <gdiplus.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "miniwin.h"
#include "util.h"

#define WM_MW_SHOW (WM_APP + 1)
#define WM_MW_QUIT (WM_APP + 2)
#define WM_MW_SNAPSHOT (WM_APP + 3)
#define TIMER_FRAME 1
#define TIMER_TOPMOST 2
#define BASE_W 380.f
#define BASE_H 112.f
#define BARS 28

enum hit { HIT_NONE, HIT_PREV, HIT_PLAY, HIT_NEXT, HIT_FAV, HIT_CLOSE, HIT_GRIP, HIT_BODY };

struct miniwin {
	SRWLOCK lock; /* guards p */
	struct player *p;
	HANDLE thread;
	DWORD thread_id;
	HWND hwnd;
	HANDLE ready;
	char *cfg_path;

	/* persisted */
	int x, y, w, h;
	float opacity;
	bool transparent, topmost, visible, placed;

	/* UI thread only */
	ULONG_PTR gdip_token;
	struct player_view v;
	uint32_t cover_seq;
	GpImage *cover, *cover_old;
	float cover_fade; /* 0..1 */
	uint32_t title_seq;
	float title_anim; /* 0..1 */
	float bars[BARS];
	enum hit hover, pressed;
	bool tracking, resizing;
	POINT rs_start;
	int rs_w0, rs_h0;
	float press_anim;
	bool dirty;
	const wchar_t *snapshot; /* when set, the next render is also saved as PNG */
};

/* ------------------------------------------------------------------ persistence */

static void save_cfg(struct miniwin *m)
{
	struct sbuf b = {0};
	sb_printf(&b, "{\"x\":%d,\"y\":%d,\"w\":%d,\"h\":%d,\"opacity\":%.2f,\"transparent\":%s,\"topmost\":%s,\"visible\":%s,\"placed\":%s}",
		  m->x, m->y, m->w, m->h, m->opacity, m->transparent ? "true" : "false", m->topmost ? "true" : "false",
		  m->visible ? "true" : "false", m->placed ? "true" : "false");
	write_file(m->cfg_path, b.s, b.len);
	sb_free(&b);
}

static void load_cfg(struct miniwin *m)
{
	m->w = (int)BASE_W;
	m->h = (int)BASE_H;
	m->opacity = 1.f;
	m->topmost = true;
	char *s = read_file(m->cfg_path, NULL);
	cJSON *j = s ? cJSON_Parse(s) : NULL;
	free(s);
	if (!j)
		return;
	const cJSON *v;
#define NUM(k, dst)                                                                       \
	if ((v = cJSON_GetObjectItemCaseSensitive(j, k)) && cJSON_IsNumber(v)) \
		dst = v->valuedouble;
#define BOOL(k, dst)                                                                    \
	if ((v = cJSON_GetObjectItemCaseSensitive(j, k)) && cJSON_IsBool(v)) \
		dst = cJSON_IsTrue(v);
	double x = 0, y = 0, w = m->w, h = m->h, o = 1;
	NUM("x", x) NUM("y", y) NUM("w", w) NUM("h", h) NUM("opacity", o)
	BOOL("transparent", m->transparent) BOOL("topmost", m->topmost) BOOL("visible", m->visible) BOOL("placed", m->placed)
#undef NUM
#undef BOOL
	m->x = (int)x;
	m->y = (int)y;
	m->w = (int)w;
	m->h = (int)h;
	m->opacity = (float)(o < 0.2 ? 0.2 : o > 1 ? 1 : o);
	cJSON_Delete(j);
}

/* ------------------------------------------------------------------ drawing helpers */

#define ARGB_(a, r, g, b) ((ARGB)(((uint32_t)(a) << 24) | ((uint32_t)(r) << 16) | ((uint32_t)(g) << 8) | (uint32_t)(b)))

static GpPath *round_rect(float x, float y, float w, float h, float r)
{
	GpPath *p = NULL;
	GdipCreatePath(FillModeAlternate, &p);
	float d = r * 2;
	if (d > w)
		d = w;
	if (d > h)
		d = h;
	GdipAddPathArc(p, x, y, d, d, 180, 90);
	GdipAddPathArc(p, x + w - d, y, d, d, 270, 90);
	GdipAddPathArc(p, x + w - d, y + h - d, d, d, 0, 90);
	GdipAddPathArc(p, x, y + h - d, d, d, 90, 90);
	GdipClosePathFigure(p);
	return p;
}

static void fill_solid(GpGraphics *g, GpPath *path, ARGB c)
{
	GpSolidFill *b = NULL;
	GdipCreateSolidFill(c, &b);
	GdipFillPath(g, (GpBrush *)b, path);
	GdipDeleteBrush((GpBrush *)b);
}

static GpLineGradient *brand_brush(float x0, float x1, BYTE alpha)
{
	GpPointF a = {x0, 0}, b = {x1 > x0 + 1 ? x1 : x0 + 1, 0};
	GpLineGradient *br = NULL;
	GdipCreateLineBrush(&a, &b, ARGB_(alpha, 139, 92, 246), ARGB_(alpha, 34, 211, 238), WrapModeTileFlipXY, &br);
	ARGB cols[3] = {ARGB_(alpha, 139, 92, 246), ARGB_(alpha, 59, 130, 246), ARGB_(alpha, 34, 211, 238)};
	REAL pos[3] = {0.f, .55f, 1.f};
	GdipSetLinePresetBlend(br, cols, pos, 3);
	return br;
}

/* font families are looked up once per UI thread and reused every frame */
static GpFontFamily *g_fam_bold, *g_fam_text;

static GpFontFamily *family(bool bold)
{
	GpFontFamily **slot = bold ? &g_fam_bold : &g_fam_text;
	if (*slot)
		return *slot;
	if (GdipCreateFontFamilyFromName(bold ? L"Segoe UI Variable Display" : L"Segoe UI Variable Text", NULL, slot) != Ok &&
	    GdipCreateFontFamilyFromName(L"Segoe UI", NULL, slot) != Ok) {
		GpFontFamily *generic = NULL;
		if (GdipGetGenericFontFamilySansSerif(&generic) != Ok || GdipCloneFontFamily(generic, slot) != Ok)
			*slot = NULL;
	}
	return *slot;
}

static void free_families(void)
{
	if (g_fam_bold)
		GdipDeleteFontFamily(g_fam_bold);
	if (g_fam_text)
		GdipDeleteFontFamily(g_fam_text);
	g_fam_bold = g_fam_text = NULL;
}

static void text(GpGraphics *g, const char *utf8, float size, int style, float x, float y, float w, float h, ARGB color,
		 bool shadow)
{
	wchar_t ws[512];
	int n = MultiByteToWideChar(CP_UTF8, 0, utf8 ? utf8 : "", -1, ws, 512);
	if (n <= 1)
		return;
	GpFontFamily *fam = family((style & FontStyleBold) != 0);
	if (!fam)
		return;
	GpFont *font = NULL;
	GdipCreateFont(fam, size, style, UnitPixel, &font);
	GpStringFormat *fmt = NULL;
	GdipCreateStringFormat(StringFormatFlagsNoWrap, LANG_NEUTRAL, &fmt);
	GdipSetStringFormatTrimming(fmt, StringTrimmingEllipsisCharacter);
	GdipSetStringFormatLineAlign(fmt, StringAlignmentCenter);
	GpSolidFill *b = NULL;
	if (shadow) {
		GdipCreateSolidFill(ARGB_(150, 0, 0, 0), &b);
		RectF rs = {x + 1, y + 1.2f, w, h};
		GdipDrawString(g, ws, n - 1, font, &rs, fmt, (GpBrush *)b);
		GdipDeleteBrush((GpBrush *)b);
	}
	GdipCreateSolidFill(color, &b);
	RectF r = {x, y, w, h};
	GdipDrawString(g, ws, n - 1, font, &r, fmt, (GpBrush *)b);
	GdipDeleteBrush((GpBrush *)b);
	GdipDeleteStringFormat(fmt);
	GdipDeleteFont(font);
}

static GpImage *decode(const unsigned char *d, size_t n)
{
	HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, n);
	if (!h)
		return NULL;
	memcpy(GlobalLock(h), d, n);
	GlobalUnlock(h);
	IStream *st = NULL;
	if (CreateStreamOnHGlobal(h, TRUE, &st) != S_OK) {
		GlobalFree(h);
		return NULL;
	}
	GpBitmap *bmp = NULL;
	GpStatus s = GdipCreateBitmapFromStream(st, &bmp);
	/* GDI+ keeps reading from the stream lazily: clone into a self-contained bitmap */
	GpImage *out = NULL;
	if (s == Ok) {
		UINT w = 0, hh = 0;
		GdipGetImageWidth((GpImage *)bmp, &w);
		GdipGetImageHeight((GpImage *)bmp, &hh);
		GpBitmap *copy = NULL;
		if (GdipCreateBitmapFromScan0((INT)w, (INT)hh, 0, PixelFormat32bppPARGB, NULL, &copy) == Ok) {
			GpGraphics *g = NULL;
			GdipGetImageGraphicsContext((GpImage *)copy, &g);
			GdipSetInterpolationMode(g, InterpolationModeHighQualityBicubic);
			GdipDrawImageRectI(g, (GpImage *)bmp, 0, 0, (INT)w, (INT)hh);
			GdipDeleteGraphics(g);
			out = (GpImage *)copy;
		}
		GdipDisposeImage((GpImage *)bmp);
	}
	IStream_Release(st);
	return out;
}

/* draws img into the square (x,y,s,s) preserving its aspect ratio (letterboxed), with alpha */
static void draw_art(GpGraphics *g, GpImage *img, float x, float y, float s, float alpha)
{
	if (!img || alpha <= 0.01f)
		return;
	UINT w = 0, h = 0;
	GdipGetImageWidth(img, &w);
	GdipGetImageHeight(img, &h);
	if (!w || !h)
		return;
	float sc = s / (float)(w > h ? w : h);
	float dw = w * sc, dh = h * sc;
	GpImageAttributes *ia = NULL;
	GdipCreateImageAttributes(&ia);
	ColorMatrix cm;
	memset(&cm, 0, sizeof cm);
	cm.m[0][0] = cm.m[1][1] = cm.m[2][2] = cm.m[4][4] = 1.f;
	cm.m[3][3] = alpha;
	GdipSetImageAttributesColorMatrix(ia, ColorAdjustTypeDefault, TRUE, &cm, NULL, ColorMatrixFlagsDefault);
	GdipDrawImageRectRect(g, img, x + (s - dw) / 2, y + (s - dh) / 2, dw, dh, 0, 0, (REAL)w, (REAL)h, UnitPixel, ia, NULL, NULL);
	GdipDisposeImageAttributes(ia);
}

/* ------------------------------------------------------------------ layout */

struct layout {
	float s, pad, art, x0, x1;
	RectF title, sub, wave, prev, play, next, fav, close, grip, prog;
};

static void layout(struct miniwin *m, struct layout *L)
{
	float W = (float)m->w, H = (float)m->h;
	float s = H / BASE_H;
	L->s = s;
	L->pad = 10 * s;
	L->art = H - 2 * L->pad;
	L->x0 = L->pad + L->art + 12 * s;
	L->x1 = W - 12 * s;
	float cw = L->x1 - L->x0;
	L->title = (RectF){L->x0, 9 * s, cw - 22 * s, 22 * s};
	L->sub = (RectF){L->x0, 30 * s, cw, 17 * s};
	L->wave = (RectF){L->x0, 52 * s, cw, 16 * s};
	float by = 74 * s, bs = 28 * s;
	L->prev = (RectF){L->x0 - 4 * s, by, bs, bs};
	L->play = (RectF){L->x0 + bs + 2 * s, by - 1 * s, bs + 2 * s, bs + 2 * s};
	L->next = (RectF){L->x0 + 2 * bs + 8 * s, by, bs, bs};
	L->fav = (RectF){L->x1 - bs + 4 * s, by, bs, bs};
	L->close = (RectF){W - 24 * s, 6 * s, 18 * s, 18 * s};
	L->grip = (RectF){W - 16 * s, H - 16 * s, 14 * s, 14 * s};
	L->prog = (RectF){L->pad, H - 3.5f * s, W - 2 * L->pad, 2 * s};
}

static bool in(const RectF *r, float x, float y)
{
	return x >= r->X && x < r->X + r->Width && y >= r->Y && y < r->Y + r->Height;
}

static enum hit hit_test(struct miniwin *m, int px, int py)
{
	struct layout L;
	layout(m, &L);
	float x = (float)px, y = (float)py;
	if (in(&L.grip, x, y))
		return HIT_GRIP;
	if (in(&L.close, x, y))
		return HIT_CLOSE;
	if (in(&L.prev, x, y))
		return HIT_PREV;
	if (in(&L.play, x, y))
		return HIT_PLAY;
	if (in(&L.next, x, y))
		return HIT_NEXT;
	if (in(&L.fav, x, y))
		return HIT_FAV;
	return HIT_BODY;
}

/* ------------------------------------------------------------------ render */

static void icon_bg(GpGraphics *g, const RectF *r, bool hover, float s)
{
	if (!hover)
		return;
	GpPath *p = round_rect(r->X + 2 * s, r->Y + 2 * s, r->Width - 4 * s, r->Height - 4 * s, 7 * s);
	fill_solid(g, p, ARGB_(28, 255, 255, 255));
	GdipDeletePath(p);
}

static void tri(GpGraphics *g, GpBrush *b, float x1, float y1, float x2, float y2, float x3, float y3)
{
	GpPointF pts[3] = {{x1, y1}, {x2, y2}, {x3, y3}};
	GdipFillPolygon(g, b, pts, 3, FillModeAlternate);
}

static void render(struct miniwin *m)
{
	if (!m->hwnd || !m->visible)
		return;
	int W = m->w, H = m->h;
	BITMAPINFO bi;
	memset(&bi, 0, sizeof bi);
	bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
	bi.bmiHeader.biWidth = W;
	bi.bmiHeader.biHeight = -H; /* top-down */
	bi.bmiHeader.biPlanes = 1;
	bi.bmiHeader.biBitCount = 32;
	bi.bmiHeader.biCompression = BI_RGB;
	void *bits = NULL;
	HDC screen = GetDC(NULL);
	HDC mem = CreateCompatibleDC(screen);
	HBITMAP dib = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
	HGDIOBJ old = SelectObject(mem, dib);

	GpBitmap *bmp = NULL;
	GdipCreateBitmapFromScan0(W, H, W * 4, PixelFormat32bppPARGB, (BYTE *)bits, &bmp);
	GpGraphics *g = NULL;
	GdipGetImageGraphicsContext((GpImage *)bmp, &g);
	GdipSetSmoothingMode(g, SmoothingModeAntiAlias8x8);
	GdipSetPixelOffsetMode(g, PixelOffsetModeHalf);
	GdipSetTextRenderingHint(g, TextRenderingHintAntiAliasGridFit);
	GdipSetInterpolationMode(g, InterpolationModeHighQualityBicubic);
	GdipGraphicsClear(g, 0);

	struct layout L;
	layout(m, &L);
	float s = L.s;
	struct player_view *v = &m->v;
	bool hover_any = m->hover != HIT_NONE;
	bool solid = !m->transparent;

	/* card */
	GpPath *card = round_rect(0.5f, 0.5f, W - 1.f, H - 1.f, 14 * s);
	if (solid) {
		GpPointF a = {0, 0}, b = {(REAL)W, (REAL)H};
		GpLineGradient *bg = NULL;
		GdipCreateLineBrush(&a, &b, ARGB_(240, 22, 20, 34), ARGB_(240, 10, 10, 16), WrapModeTile, &bg);
		GdipFillPath(g, (GpBrush *)bg, card);
		GdipDeleteBrush((GpBrush *)bg);
		/* soft violet glow in the corner */
		GpPath *glow = NULL;
		GdipCreatePath(FillModeAlternate, &glow);
		GdipAddPathEllipse(glow, -W * .35f, -H * 1.1f, W * .9f, H * 2.2f);
		GpPathGradient *pg = NULL;
		GdipCreatePathGradientFromPath(glow, &pg);
		GdipSetPathGradientCenterColor(pg, ARGB_(46, 139, 92, 246));
		ARGB edge = 0;
		INT cnt = 1;
		GdipSetPathGradientSurroundColorsWithCount(pg, &edge, &cnt);
		GdipSetClipPath(g, card, CombineModeReplace);
		GdipFillPath(g, (GpBrush *)pg, glow);
		GdipResetClip(g);
		GdipDeleteBrush((GpBrush *)pg);
		GdipDeletePath(glow);
		GpPen *pen = NULL;
		GdipCreatePen1(ARGB_(70, 139, 92, 246), 1.f, UnitPixel, &pen);
		GdipDrawPath(g, pen, card);
		GdipDeletePen(pen);
	} else if (hover_any) {
		fill_solid(g, card, ARGB_(70, 10, 10, 16)); /* a faint plate while the mouse is over it */
	}

	/* artwork (aspect preserved), with a crossfade */
	GpPath *art = round_rect(L.pad, L.pad, L.art, L.art, 9 * s);
	fill_solid(g, art, ARGB_(255, 26, 25, 36));
	GdipSetClipPath(g, art, CombineModeReplace);
	if (m->cover_old && m->cover_fade < 1.f)
		draw_art(g, m->cover_old, L.pad, L.pad, L.art, 1.f - m->cover_fade);
	if (m->cover)
		draw_art(g, m->cover, L.pad, L.pad, L.art, m->cover_fade);
	else if (!m->cover_old) { /* music note placeholder */
		GpSolidFill *nb = NULL;
		GdipCreateSolidFill(ARGB_(90, 152, 151, 173), &nb);
		float cx = L.pad + L.art / 2, cy = L.pad + L.art / 2;
		GdipFillEllipse(g, (GpBrush *)nb, cx - 12 * s, cy + 2 * s, 12 * s, 10 * s);
		GdipFillRectangle(g, (GpBrush *)nb, cx - 2 * s, cy - 18 * s, 3 * s, 25 * s);
		GdipDeleteBrush((GpBrush *)nb);
	}
	if (v->status == ST_PAUSED) {
		GpSolidFill *dim = NULL;
		GdipCreateSolidFill(ARGB_(110, 0, 0, 0), &dim);
		GdipFillRectangle(g, (GpBrush *)dim, L.pad, L.pad, L.art, L.art);
		GdipDeleteBrush((GpBrush *)dim);
	}
	GdipResetClip(g);
	GpPen *apen = NULL;
	GdipCreatePen1(ARGB_(26, 255, 255, 255), 1.f, UnitPixel, &apen);
	GdipDrawPath(g, apen, art);
	GdipDeletePen(apen);
	GdipDeletePath(art);

	/* text: slides up and fades in on a new song */
	float ta = m->title_anim, dy = (1.f - ta) * 10 * s;
	BYTE talpha = (BYTE)(255 * ta);
	char sub[400];
	const char *title = v->has_track ? v->title : (v->status == ST_SIGNIN ? "Sign in to Epidemic Sound" : "SONORA");
	if (v->has_track)
		snprintf(sub, sizeof sub, "%s%s%s", v->artists, v->genre[0] ? "  •  " : "", v->genre);
	else if (v->message[0])
		snprintf(sub, sizeof sub, "%s", v->message);
	else
		snprintf(sub, sizeof sub, "%s", v->status == ST_LOADING ? "Finding a song…" : "Press play or pick a mode");
	text(g, title, 15.5f * s, FontStyleBold, L.title.X - 2 * s, L.title.Y + dy, L.title.Width, L.title.Height,
	     ARGB_(talpha, 236, 235, 244), !solid);
	text(g, sub, 12 * s, FontStyleRegular, L.sub.X - 1 * s, L.sub.Y + dy * .6f, L.sub.Width, L.sub.Height,
	     ARGB_((BYTE)(talpha * .7f + 40 * (1 - ta)), 152, 151, 173), !solid);

	/* waveform */
	GpLineGradient *wb = brand_brush(L.wave.X, L.wave.X + L.wave.Width, 235);
	float gap = 2.5f * s, bw = (L.wave.Width - gap * (BARS - 1)) / BARS;
	for (int i = 0; i < BARS; i++) {
		float h = m->bars[i] * L.wave.Height;
		if (h < 2 * s)
			h = 2 * s;
		GpPath *bp = round_rect(L.wave.X + i * (bw + gap), L.wave.Y + (L.wave.Height - h) / 2, bw, h, bw / 2);
		GdipFillPath(g, (GpBrush *)wb, bp);
		GdipDeletePath(bp);
	}
	GdipDeleteBrush((GpBrush *)wb);

	/* controls */
	GpSolidFill *ib = NULL;
	GdipCreateSolidFill(ARGB_(230, 220, 219, 232), &ib);
	icon_bg(g, &L.prev, m->hover == HIT_PREV, s);
	icon_bg(g, &L.next, m->hover == HIT_NEXT, s);
	icon_bg(g, &L.fav, m->hover == HIT_FAV, s);
	float cy = L.prev.Y + L.prev.Height / 2, cx = L.prev.X + L.prev.Width / 2, u = 5.5f * s;
	tri(g, (GpBrush *)ib, cx + u, cy - u, cx + u, cy + u, cx - u * .7f, cy);
	GdipFillRectangle(g, (GpBrush *)ib, cx - u * .7f - 2 * s, cy - u, 2 * s, 2 * u);
	cx = L.next.X + L.next.Width / 2;
	tri(g, (GpBrush *)ib, cx - u, cy - u, cx - u, cy + u, cx + u * .7f, cy);
	GdipFillRectangle(g, (GpBrush *)ib, cx + u * .7f, cy - u, 2 * s, 2 * u);
	/* play: gradient square */
	float press = m->pressed == HIT_PLAY ? .92f : 1.f;
	RectF P = L.play;
	float pw = P.Width * press, ph = P.Height * press;
	GpPath *pp = round_rect(P.X + (P.Width - pw) / 2, P.Y + (P.Height - ph) / 2, pw, ph, 8 * s);
	GpLineGradient *pgb = brand_brush(P.X, P.X + P.Width, m->hover == HIT_PLAY ? 255 : 235);
	GdipFillPath(g, (GpBrush *)pgb, pp);
	GdipDeleteBrush((GpBrush *)pgb);
	GdipDeletePath(pp);
	GpSolidFill *wbr = NULL;
	GdipCreateSolidFill(ARGB_(255, 255, 255, 255), &wbr);
	float pcx = P.X + P.Width / 2, pcy = P.Y + P.Height / 2, q = 5.5f * s;
	if (v->status == ST_PLAYING) {
		GdipFillRectangle(g, (GpBrush *)wbr, pcx - q * .8f, pcy - q, q * .55f, 2 * q);
		GdipFillRectangle(g, (GpBrush *)wbr, pcx + q * .25f, pcy - q, q * .55f, 2 * q);
	} else {
		tri(g, (GpBrush *)wbr, pcx - q * .7f, pcy - q, pcx - q * .7f, pcy + q, pcx + q, pcy);
	}
	GdipDeleteBrush((GpBrush *)wbr);
	/* favourite heart */
	if (v->has_track) {
		float hx = L.fav.X + L.fav.Width / 2, hy = L.fav.Y + L.fav.Height / 2, r = 3.4f * s;
		GpPath *heart = NULL;
		GdipCreatePath(FillModeWinding, &heart);
		GdipAddPathEllipse(heart, hx - 2 * r, hy - 1.6f * r, 2 * r, 2 * r);
		GdipAddPathEllipse(heart, hx, hy - 1.6f * r, 2 * r, 2 * r);
		GpPointF tp[3] = {{hx - 2 * r + .3f * s, hy - .2f * r}, {hx + 2 * r - .3f * s, hy - .2f * r}, {hx, hy + 2.1f * r}};
		GdipAddPathPolygon(heart, tp, 3);
		if (v->favorite) {
			fill_solid(g, heart, ARGB_(255, 244, 114, 182));
		} else {
			GpPen *hp = NULL;
			GdipCreatePen1(ARGB_(150, 220, 219, 232), 1.3f * s, UnitPixel, &hp);
			GdipDrawPath(g, hp, heart);
			GdipDeletePen(hp);
		}
		GdipDeletePath(heart);
	}
	GdipDeleteBrush((GpBrush *)ib);

	/* progress */
	if (v->duration > 0) {
		GpSolidFill *track = NULL;
		GdipCreateSolidFill(ARGB_(30, 255, 255, 255), &track);
		GdipFillRectangle(g, (GpBrush *)track, L.prog.X, L.prog.Y, L.prog.Width, L.prog.Height);
		GdipDeleteBrush((GpBrush *)track);
		float f = (float)(v->position / v->duration);
		f = f < 0 ? 0 : f > 1 ? 1 : f;
		GpLineGradient *pb = brand_brush(L.prog.X, L.prog.X + L.prog.Width, 255);
		GdipFillRectangle(g, (GpBrush *)pb, L.prog.X, L.prog.Y, L.prog.Width * f, L.prog.Height);
		GdipDeleteBrush((GpBrush *)pb);
	}

	/* hover-only chrome: close button and resize grip */
	if (hover_any) {
		GpPen *cp = NULL;
		GdipCreatePen1(ARGB_(m->hover == HIT_CLOSE ? 240 : 140, 220, 219, 232), 1.5f * s, UnitPixel, &cp);
		float k = 4 * s, ccx = L.close.X + L.close.Width / 2, ccy = L.close.Y + L.close.Height / 2;
		GdipDrawLine(g, cp, ccx - k, ccy - k, ccx + k, ccy + k);
		GdipDrawLine(g, cp, ccx - k, ccy + k, ccx + k, ccy - k);
		GdipDrawLine(g, cp, L.grip.X + L.grip.Width - 2 * s, L.grip.Y + 4 * s, L.grip.X + 4 * s, L.grip.Y + L.grip.Height - 2 * s);
		GdipDrawLine(g, cp, L.grip.X + L.grip.Width - 2 * s, L.grip.Y + 8 * s, L.grip.X + 8 * s, L.grip.Y + L.grip.Height - 2 * s);
		GdipDeletePen(cp);
	}
	GdipDeletePath(card);
	GdipDeleteGraphics(g);
	if (m->snapshot) {
		static const CLSID png = {0x557cf406, 0x1a04, 0x11d3, {0x9a, 0x73, 0x00, 0x00, 0xf8, 0x1e, 0xf3, 0x2e}};
		GdipSaveImageToFile((GpImage *)bmp, m->snapshot, &png, NULL);
		m->snapshot = NULL;
	}
	GdipDisposeImage((GpImage *)bmp);

	POINT dst = {m->x, m->y}, src = {0, 0};
	SIZE sz = {W, H};
	BLENDFUNCTION bf = {AC_SRC_OVER, 0, (BYTE)(255 * m->opacity), AC_SRC_ALPHA};
	UpdateLayeredWindow(m->hwnd, screen, &dst, &sz, mem, &src, 0, &bf, ULW_ALPHA);
	SelectObject(mem, old);
	DeleteObject(dib);
	DeleteDC(mem);
	ReleaseDC(NULL, screen);
}

/* ------------------------------------------------------------------ state & animation */

static void send_cmd(struct miniwin *m, const char *name)
{
	AcquireSRWLockShared(&m->lock);
	if (m->p)
		player_cmd(m->p, name, NULL);
	ReleaseSRWLockShared(&m->lock);
}

/* pulls the player state; returns true when something needs a redraw */
static bool update(struct miniwin *m)
{
	struct player_view v;
	memset(&v, 0, sizeof v);
	unsigned char *cd = NULL;
	size_t cl = 0;
	uint32_t cseq = 0;
	bool have_cover = false;
	AcquireSRWLockShared(&m->lock);
	if (m->p) {
		player_view(m->p, &v);
		if (v.cover_seq != m->cover_seq)
			have_cover = player_cover(m->p, &cseq, &cd, &cl, NULL, 0);
	} else {
		v.status = ST_IDLE;
		snprintf(v.message, sizeof v.message, "Add the SONORA source in OBS");
	}
	ReleaseSRWLockShared(&m->lock);

	bool dirty = m->dirty || memcmp(&v, &m->v, sizeof v) != 0;
	if (v.cover_seq != m->cover_seq) {
		if (m->cover_old)
			GdipDisposeImage(m->cover_old);
		m->cover_old = m->cover;
		m->cover = have_cover ? decode(cd, cl) : NULL;
		m->cover_fade = 0;
		m->cover_seq = v.cover_seq;
	}
	free(cd);
	if (v.seq != m->title_seq) {
		m->title_seq = v.seq;
		m->title_anim = 0;
	}
	m->v = v;
	if (m->cover_fade < 1.f) {
		m->cover_fade += 0.08f;
		if (m->cover_fade >= 1.f) {
			m->cover_fade = 1.f;
			if (m->cover_old) {
				GdipDisposeImage(m->cover_old);
				m->cover_old = NULL;
			}
		}
		dirty = true;
	}
	if (m->title_anim < 1.f) {
		m->title_anim += 0.09f;
		if (m->title_anim > 1.f)
			m->title_anim = 1.f;
		dirty = true;
	}
	bool live = v.status == ST_PLAYING;
	double t = (double)GetTickCount64() / 1000.0;
	for (int i = 0; i < BARS; i++) {
		float x = fabsf((float)i - (BARS - 1) / 2.f) / ((BARS - 1) / 2.f);
		float band = x * 6.99f;
		int lo = (int)band;
		float f = band - (float)lo, lv = v.levels[lo] * (1 - f) + v.levels[lo < 6 ? lo + 1 : 6] * f;
		lv *= .78f + .22f * (float)sin(t * 3.8 + i * .7);
		float want = live ? (lv < .08f ? .08f : lv > 1 ? 1 : lv) : .08f;
		float k = want > m->bars[i] ? .5f : .14f;
		float nb = m->bars[i] + (want - m->bars[i]) * k;
		if (fabsf(nb - m->bars[i]) > .002f)
			dirty = true;
		m->bars[i] = nb;
	}
	m->dirty = false;
	return dirty;
}

static void set_visible(struct miniwin *m, bool show)
{
	if (show == m->visible && (!show || IsWindowVisible(m->hwnd)))
		return;
	m->visible = show;
	if (show) {
		if (!m->placed) { /* first time: bottom-right of the primary work area */
			RECT wa;
			SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
			UINT dpi = GetDpiForWindow(m->hwnd);
			float k = dpi ? dpi / 96.f : 1.f;
			m->w = (int)(BASE_W * k);
			m->h = (int)(BASE_H * k);
			m->x = wa.right - m->w - (int)(24 * k);
			m->y = wa.bottom - m->h - (int)(24 * k);
			m->placed = true;
		}
		/* keep it on a visible monitor */
		RECT r = {m->x, m->y, m->x + m->w, m->y + m->h};
		HMONITOR mon = MonitorFromRect(&r, MONITOR_DEFAULTTONEAREST);
		MONITORINFO mi = {sizeof mi};
		if (GetMonitorInfoW(mon, &mi)) {
			if (m->x + m->w < mi.rcWork.left + 40 || m->x > mi.rcWork.right - 40)
				m->x = mi.rcWork.right - m->w - 24;
			if (m->y < mi.rcWork.top || m->y > mi.rcWork.bottom - 40)
				m->y = mi.rcWork.bottom - m->h - 24;
		}
		m->dirty = true;
		update(m);
		render(m);
		SetWindowPos(m->hwnd, m->topmost ? HWND_TOPMOST : HWND_NOTOPMOST, m->x, m->y, m->w, m->h,
			     SWP_NOACTIVATE | SWP_SHOWWINDOW);
		SetTimer(m->hwnd, TIMER_FRAME, 33, NULL);
		SetTimer(m->hwnd, TIMER_TOPMOST, 2000, NULL);
	} else {
		KillTimer(m->hwnd, TIMER_FRAME);
		KillTimer(m->hwnd, TIMER_TOPMOST);
		ShowWindow(m->hwnd, SW_HIDE);
	}
	AcquireSRWLockShared(&m->lock);
	if (m->p)
		player_set_mini_visible(m->p, show);
	ReleaseSRWLockShared(&m->lock);
	save_cfg(m);
}

/* ------------------------------------------------------------------ window procedure */

enum { MENU_OP100 = 1, MENU_OP85, MENU_OP70, MENU_OP50, MENU_TRANSPARENT, MENU_TOPMOST, MENU_RESET, MENU_HIDE };

static void context_menu(struct miniwin *m, int sx, int sy)
{
	HMENU h = CreatePopupMenu();
	HMENU op = CreatePopupMenu();
	int cur = (int)(m->opacity * 100 + .5f);
	AppendMenuW(op, MF_STRING | (cur == 100 ? MF_CHECKED : 0), MENU_OP100, L"100%");
	AppendMenuW(op, MF_STRING | (cur == 85 ? MF_CHECKED : 0), MENU_OP85, L"85%");
	AppendMenuW(op, MF_STRING | (cur == 70 ? MF_CHECKED : 0), MENU_OP70, L"70%");
	AppendMenuW(op, MF_STRING | (cur == 50 ? MF_CHECKED : 0), MENU_OP50, L"50%");
	AppendMenuW(h, MF_POPUP, (UINT_PTR)op, L"Opacity (or Ctrl + mouse wheel)");
	AppendMenuW(h, MF_STRING | (m->transparent ? MF_CHECKED : 0), MENU_TRANSPARENT, L"Transparent background");
	AppendMenuW(h, MF_STRING | (m->topmost ? MF_CHECKED : 0), MENU_TOPMOST, L"Always on top");
	AppendMenuW(h, MF_STRING, MENU_RESET, L"Reset size");
	AppendMenuW(h, MF_SEPARATOR, 0, NULL);
	AppendMenuW(h, MF_STRING, MENU_HIDE, L"Hide (Ctrl+Alt+M)");
	SetForegroundWindow(m->hwnd);
	int c = TrackPopupMenu(h, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY, sx, sy, 0, m->hwnd, NULL);
	DestroyMenu(h);
	switch (c) {
	case MENU_OP100: m->opacity = 1.f; break;
	case MENU_OP85: m->opacity = .85f; break;
	case MENU_OP70: m->opacity = .7f; break;
	case MENU_OP50: m->opacity = .5f; break;
	case MENU_TRANSPARENT: m->transparent = !m->transparent; break;
	case MENU_TOPMOST:
		m->topmost = !m->topmost;
		SetWindowPos(m->hwnd, m->topmost ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
		break;
	case MENU_RESET: {
		UINT dpi = GetDpiForWindow(m->hwnd);
		float k = dpi ? dpi / 96.f : 1.f;
		m->w = (int)(BASE_W * k);
		m->h = (int)(BASE_H * k);
		break;
	}
	case MENU_HIDE: set_visible(m, false); return;
	default: return;
	}
	m->dirty = true;
	render(m);
	save_cfg(m);
}

static LRESULT CALLBACK wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
	struct miniwin *m = (struct miniwin *)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
	switch (msg) {
	case WM_NCCREATE: {
		CREATESTRUCTW *cs = (CREATESTRUCTW *)lp;
		SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)cs->lpCreateParams);
		return DefWindowProcW(hwnd, msg, wp, lp);
	}
	case WM_MW_SHOW:
		set_visible(m, wp == 2 ? !m->visible : wp != 0);
		return 0;
	case WM_MW_QUIT:
		DestroyWindow(hwnd);
		return 0;
	case WM_MW_SNAPSHOT:
		update(m);
		m->snapshot = (const wchar_t *)lp;
		render(m);
		m->snapshot = NULL;
		return 0;
	case WM_TIMER:
		if (wp == TIMER_FRAME) {
			if (update(m))
				render(m);
		} else if (wp == TIMER_TOPMOST && m->topmost) {
			SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
		}
		return 0;
	case WM_MOUSEACTIVATE:
		return MA_NOACTIVATE; /* never steal focus from the game */
	case WM_SETCURSOR: {
		POINT pt;
		GetCursorPos(&pt);
		ScreenToClient(hwnd, &pt);
		enum hit h = m->resizing ? HIT_GRIP : hit_test(m, pt.x, pt.y);
		SetCursor(LoadCursorW(NULL, h == HIT_GRIP ? IDC_SIZENWSE : (h == HIT_BODY ? IDC_SIZEALL : IDC_HAND)));
		return TRUE;
	}
	case WM_MOUSEMOVE: {
		int px = GET_X_LPARAM(lp), py = GET_Y_LPARAM(lp);
		if (!m->tracking) {
			TRACKMOUSEEVENT t = {sizeof t, TME_LEAVE, hwnd, 0};
			TrackMouseEvent(&t);
			m->tracking = true;
		}
		if (m->resizing) {
			POINT pt;
			GetCursorPos(&pt);
			UINT dpi = GetDpiForWindow(hwnd);
			float k = dpi ? dpi / 96.f : 1.f;
			int nw = m->rs_w0 + (pt.x - m->rs_start.x);
			float aspect = BASE_H / BASE_W;
			int minw = (int)(260 * k), maxw = (int)(760 * k);
			nw = nw < minw ? minw : nw > maxw ? maxw : nw;
			m->w = nw;
			m->h = (int)(nw * aspect + .5f);
			m->dirty = true;
			render(m);
			return 0;
		}
		enum hit h = hit_test(m, px, py);
		if (h != m->hover) {
			m->hover = h;
			m->dirty = true;
			render(m);
		}
		return 0;
	}
	case WM_MOUSELEAVE:
		m->tracking = false;
		m->hover = HIT_NONE;
		m->dirty = true;
		render(m);
		return 0;
	case WM_LBUTTONDOWN: {
		enum hit h = hit_test(m, GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
		if (h == HIT_BODY) { /* drag to move */
			ReleaseCapture();
			SendMessageW(hwnd, WM_NCLBUTTONDOWN, HTCAPTION, 0);
			return 0;
		}
		if (h == HIT_GRIP) {
			m->resizing = true;
			GetCursorPos(&m->rs_start);
			m->rs_w0 = m->w;
			m->rs_h0 = m->h;
			SetCapture(hwnd);
			return 0;
		}
		m->pressed = h;
		m->dirty = true;
		render(m);
		SetCapture(hwnd);
		return 0;
	}
	case WM_LBUTTONUP: {
		ReleaseCapture();
		if (m->resizing) {
			m->resizing = false;
			save_cfg(m);
			return 0;
		}
		enum hit h = hit_test(m, GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
		enum hit was = m->pressed;
		m->pressed = HIT_NONE;
		m->dirty = true;
		if (h == was) {
			if (h == HIT_PLAY)
				send_cmd(m, "toggle");
			else if (h == HIT_PREV)
				send_cmd(m, "prev");
			else if (h == HIT_NEXT)
				send_cmd(m, "next");
			else if (h == HIT_FAV)
				send_cmd(m, "fav");
			else if (h == HIT_CLOSE) {
				set_visible(m, false);
				return 0;
			}
		}
		render(m);
		return 0;
	}
	case WM_MOUSEWHEEL: {
		int d = GET_WHEEL_DELTA_WPARAM(wp);
		if (GET_KEYSTATE_WPARAM(wp) & MK_CONTROL) {
			m->opacity += d > 0 ? .05f : -.05f;
			m->opacity = m->opacity < .2f ? .2f : m->opacity > 1.f ? 1.f : m->opacity;
			m->dirty = true;
			render(m);
			save_cfg(m);
		} else {
			AcquireSRWLockShared(&m->lock);
			if (m->p) {
				struct sbuf st = {0};
				player_state_json(m->p, &st);
				const char *vp = strstr(st.s, "\"volume\":");
				int vol = vp ? atoi(vp + 9) : 80;
				vol += d > 0 ? 5 : -5;
				char a[8];
				snprintf(a, sizeof a, "%d", vol < 0 ? 0 : vol > 100 ? 100 : vol);
				player_cmd(m->p, "vol", a);
				sb_free(&st);
			}
			ReleaseSRWLockShared(&m->lock);
		}
		return 0;
	}
	case WM_RBUTTONUP: {
		POINT pt = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
		ClientToScreen(hwnd, &pt);
		context_menu(m, pt.x, pt.y);
		return 0;
	}
	case WM_MOVE: {
		RECT r;
		GetWindowRect(hwnd, &r);
		m->x = r.left;
		m->y = r.top;
		return 0;
	}
	case WM_EXITSIZEMOVE:
		save_cfg(m);
		return 0;
	case WM_DPICHANGED: {
		RECT *r = (RECT *)lp;
		m->x = r->left;
		m->y = r->top;
		float k = HIWORD(wp) / 96.f;
		m->h = (int)(m->h / (float)m->w * (BASE_W * k) + .5f);
		m->w = (int)(BASE_W * k);
		m->dirty = true;
		render(m);
		return 0;
	}
	case WM_DESTROY:
		KillTimer(hwnd, TIMER_FRAME);
		KillTimer(hwnd, TIMER_TOPMOST);
		PostQuitMessage(0);
		return 0;
	}
	return DefWindowProcW(hwnd, msg, wp, lp);
}

static DWORD WINAPI ui_thread(LPVOID arg)
{
	struct miniwin *m = arg;
	GdiplusStartupInput in;
	memset(&in, 0, sizeof in);
	in.GdiplusVersion = 1;
	GdiplusStartup(&m->gdip_token, &in, NULL);

	WNDCLASSEXW wc;
	memset(&wc, 0, sizeof wc);
	wc.cbSize = sizeof wc;
	wc.lpfnWndProc = wndproc;
	wc.hInstance = GetModuleHandleW(NULL);
	wc.lpszClassName = L"SONORA.MiniWidget";
	wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
	RegisterClassExW(&wc);
	m->hwnd = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | (m->topmost ? WS_EX_TOPMOST : 0),
				  wc.lpszClassName, L"SONORA", WS_POPUP, m->x, m->y, m->w, m->h, NULL, NULL, wc.hInstance, m);
	SetEvent(m->ready);
	if (m->hwnd && m->visible) {
		m->visible = false;
		set_visible(m, true);
	}
	MSG msg;
	while (GetMessageW(&msg, NULL, 0, 0) > 0) {
		TranslateMessage(&msg);
		DispatchMessageW(&msg);
	}
	if (m->cover)
		GdipDisposeImage(m->cover);
	if (m->cover_old)
		GdipDisposeImage(m->cover_old);
	m->cover = m->cover_old = NULL;
	UnregisterClassW(wc.lpszClassName, wc.hInstance);
	free_families();
	GdiplusShutdown(m->gdip_token);
	return 0;
}

/* ------------------------------------------------------------------ public API */

struct miniwin *miniwin_create(const char *config_dir)
{
	struct miniwin *m = calloc(1, sizeof(*m));
	if (!m)
		return NULL;
	InitializeSRWLock(&m->lock);
	struct sbuf p = {0};
	sb_printf(&p, "%s/mini.json", config_dir ? config_dir : ".");
	m->cfg_path = sb_take(&p);
	load_cfg(m);
	m->ready = CreateEventW(NULL, TRUE, FALSE, NULL);
	m->thread = CreateThread(NULL, 0, ui_thread, m, 0, &m->thread_id);
	if (m->thread)
		WaitForSingleObject(m->ready, 5000);
	return m;
}

void miniwin_destroy(struct miniwin *m)
{
	if (!m)
		return;
	if (m->hwnd) {
		PostMessageW(m->hwnd, WM_MW_QUIT, 0, 0);
		WaitForSingleObject(m->thread, 5000);
	}
	if (m->thread)
		CloseHandle(m->thread);
	if (m->ready)
		CloseHandle(m->ready);
	free(m->cfg_path);
	free(m);
}

void miniwin_set_player(struct miniwin *m, struct player *p)
{
	if (!m)
		return;
	AcquireSRWLockExclusive(&m->lock);
	m->p = p;
	if (p)
		player_set_mini_visible(p, m->visible);
	ReleaseSRWLockExclusive(&m->lock);
}

void miniwin_toggle(struct miniwin *m)
{
	if (m && m->hwnd)
		PostMessageW(m->hwnd, WM_MW_SHOW, 2, 0);
}

void miniwin_show(struct miniwin *m, bool show)
{
	if (m && m->hwnd)
		PostMessageW(m->hwnd, WM_MW_SHOW, show ? 1 : 0, 0);
}

bool miniwin_visible(struct miniwin *m)
{
	return m && m->visible;
}

void *miniwin_hwnd(struct miniwin *m)
{
	return m ? m->hwnd : NULL;
}

bool miniwin_snapshot(struct miniwin *m, const wchar_t *png_path)
{
	return m && m->hwnd && SendMessageW(m->hwnd, WM_MW_SNAPSHOT, 0, (LPARAM)png_path) == 0;
}
