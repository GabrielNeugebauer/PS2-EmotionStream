/* Screen capture. Desktop Duplication hands over each new picture as a texture;
   the graphics card shrinks it, so that only a small picture has to be read
   back. GDI is slower but works in remote sessions and odd driver setups. */
#define COBJMACROS
#include "host.h"

#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi1_2.h>
#include <math.h>
#include <stdio.h>

#include <libavutil/frame.h>
#include <libswscale/swscale.h>

#define RELEASE(p) do { if (p) { IUnknown_Release((IUnknown *)(p)); (p) = NULL; } } while (0)

struct capture {
	enum source source;
	int width, height; /* of the result */
	RECT rect;         /* of the monitor */
	struct SwsContext *sws;

	/* GDI */
	HDC screen_dc, dc;
	HBITMAP bitmap;
	HGDIOBJ old_bitmap;
	uint8_t *pixels;

	/* Desktop Duplication */
	ID3D11Device *device;
	ID3D11DeviceContext *ctx;
	IDXGIOutputDuplication *dup;
	ID3D11Texture2D *screen, *target, *staging;
	ID3D11ShaderResourceView *screen_view;
	ID3D11RenderTargetView *target_view;
	ID3D11VertexShader *vs;
	ID3D11PixelShader *ps;
	ID3D11SamplerState *sampler;
	ID3D11Buffer *constants;
	ID3D11BlendState *blend_over, *blend_invert;
	int screen_w, screen_h, have_picture;
	ID3D11ShaderResourceView *cursor, *cursor_invert;
	int cursor_w, cursor_h, cursor_visible;
	POINT cursor_pos;
	uint8_t *shape;
	UINT shape_size;

	/* test pictures */
	int tick;
	uint8_t sine[256];
};

/* ---- monitors ---- */

struct monitor_list {
	struct monitor *m;
	int n, max;
};

static BOOL CALLBACK add_monitor(HMONITOR handle, HDC dc, LPRECT rect, LPARAM arg)
{
	struct monitor_list *l = (struct monitor_list *)arg;
	MONITORINFO info = {.cbSize = sizeof(info)};
	int i = l->n;

	(void)dc;
	if (l->n == l->max)
		return FALSE;
	GetMonitorInfoW(handle, &info);
	if (info.dwFlags & MONITORINFOF_PRIMARY) { /* goes first */
		memmove(l->m + 1, l->m, l->n * sizeof(*l->m));
		i = 0;
	}
	l->m[i].handle = handle;
	l->m[i].rect = *rect;
	l->n++;
	return TRUE;
}

int list_monitors(struct monitor *m, int max)
{
	struct monitor_list l = {m, 0, max};
	int i;

	EnumDisplayMonitors(NULL, NULL, add_monitor, (LPARAM)&l);
	for (i = 0; i < l.n; i++)
		swprintf(m[i].label, 64, L"Monitor %d: %ldx%ld%ls", i + 1, m[i].rect.right - m[i].rect.left,
			 m[i].rect.bottom - m[i].rect.top, i ? L"" : L" (main)");
	return l.n;
}

/* ---- Desktop Duplication ---- */

/* Averages the area that each output pixel covers: `taps` bilinear samples,
   evenly spaced. Just one would flicker badly when shrinking 4K to 480 lines. */
static const char SHADER[] =
	"cbuffer C : register(b0) { float4 rect; float2 area; int2 taps; };\n"
	"Texture2D tex : register(t0); SamplerState smp : register(s0);\n"
	"struct V { float4 pos : SV_Position; float2 uv : TEXCOORD; };\n"
	"V vs(uint id : SV_VertexID) { V v; v.uv = float2(id & 1, id >> 1);\n"
	"  v.pos = float4(lerp(rect.xy, rect.zw, v.uv), 0, 1); return v; }\n"
	"float4 ps(V v) : SV_Target { float4 sum = 0;\n"
	"  [loop] for (int y = 0; y < taps.y; y++) [loop] for (int x = 0; x < taps.x; x++)\n"
	"    sum += tex.SampleLevel(smp, v.uv + ((float2(x, y) + 0.5) / taps - 0.5) * area, 0);\n"
	"  return sum / (taps.x * taps.y); }\n";

struct constants {
	float rect[4];
	float area[2];
	INT taps[2];
};

static int make_shaders(struct capture *c)
{
	pD3DCompile compile;
	HMODULE dll = LoadLibraryW(L"d3dcompiler_47.dll"); /* part of Windows since 8.1 */
	ID3DBlob *vs = NULL, *ps = NULL, *err = NULL;
	D3D11_SAMPLER_DESC sd = {.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT, .AddressU = D3D11_TEXTURE_ADDRESS_CLAMP,
				 .AddressV = D3D11_TEXTURE_ADDRESS_CLAMP, .AddressW = D3D11_TEXTURE_ADDRESS_CLAMP};
	D3D11_BUFFER_DESC bd = {.ByteWidth = sizeof(struct constants), .BindFlags = D3D11_BIND_CONSTANT_BUFFER};
	D3D11_BLEND_DESC blend = {0};
	D3D11_RENDER_TARGET_BLEND_DESC *b = &blend.RenderTarget[0];
	HRESULT hr;

	compile = dll ? (pD3DCompile)(void *)GetProcAddress(dll, "D3DCompile") : NULL;
	if (!compile)
		return 0;
	hr = compile(SHADER, sizeof(SHADER) - 1, NULL, NULL, NULL, "vs", "vs_4_0", 0, 0, &vs, &err);
	RELEASE(err);
	if (SUCCEEDED(hr))
		hr = compile(SHADER, sizeof(SHADER) - 1, NULL, NULL, NULL, "ps", "ps_4_0", 0, 0, &ps, &err);
	RELEASE(err);
	if (SUCCEEDED(hr))
		hr = ID3D11Device_CreateVertexShader(c->device, ID3D10Blob_GetBufferPointer(vs), ID3D10Blob_GetBufferSize(vs), NULL, &c->vs);
	if (SUCCEEDED(hr))
		hr = ID3D11Device_CreatePixelShader(c->device, ID3D10Blob_GetBufferPointer(ps), ID3D10Blob_GetBufferSize(ps), NULL, &c->ps);
	RELEASE(vs);
	RELEASE(ps);
	if (SUCCEEDED(hr))
		hr = ID3D11Device_CreateSamplerState(c->device, &sd, &c->sampler);
	if (SUCCEEDED(hr))
		hr = ID3D11Device_CreateBuffer(c->device, &bd, NULL, &c->constants);

	b->BlendEnable = TRUE;
	b->BlendOp = b->BlendOpAlpha = D3D11_BLEND_OP_ADD;
	b->RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
	b->SrcBlend = b->SrcBlendAlpha = D3D11_BLEND_ONE;
	b->DestBlend = b->DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
	if (SUCCEEDED(hr))
		hr = ID3D11Device_CreateBlendState(c->device, &blend, &c->blend_over);
	b->SrcBlend = D3D11_BLEND_INV_DEST_COLOR;
	if (SUCCEEDED(hr))
		hr = ID3D11Device_CreateBlendState(c->device, &blend, &c->blend_invert);
	return SUCCEEDED(hr);
}

static HRESULT make_texture(struct capture *c, int w, int h, D3D11_USAGE usage, UINT bind, const void *data, ID3D11Texture2D **out)
{
	D3D11_TEXTURE2D_DESC d = {.Width = w, .Height = h, .MipLevels = 1, .ArraySize = 1, .Format = DXGI_FORMAT_B8G8R8A8_UNORM,
				  .SampleDesc = {1, 0}, .Usage = usage, .BindFlags = bind,
				  .CPUAccessFlags = usage == D3D11_USAGE_STAGING ? D3D11_CPU_ACCESS_READ : 0};
	D3D11_SUBRESOURCE_DATA init = {data, w * 4, 0};

	return ID3D11Device_CreateTexture2D(c->device, &d, data ? &init : NULL, out);
}

/* Finds the graphics card and output that drive a monitor. */
static IDXGIOutput *find_output(HMONITOR monitor, IDXGIAdapter1 **adapter)
{
	IDXGIFactory1 *factory = NULL;
	IDXGIOutput *out = NULL;
	UINT i, j;

	*adapter = NULL;
	if (FAILED(CreateDXGIFactory1(&IID_IDXGIFactory1, (void **)&factory)))
		return NULL;
	for (i = 0; SUCCEEDED(IDXGIFactory1_EnumAdapters1(factory, i, adapter)); i++) {
		for (j = 0; SUCCEEDED(IDXGIAdapter1_EnumOutputs(*adapter, j, &out)); j++) {
			DXGI_OUTPUT_DESC d;
			IDXGIOutput_GetDesc(out, &d);
			if (d.Monitor == monitor)
				goto done;
			RELEASE(out);
		}
		RELEASE(*adapter);
	}
done:
	RELEASE(factory);
	return out;
}

static int open_duplication(struct capture *c, HMONITOR monitor)
{
	IDXGIAdapter1 *adapter;
	IDXGIOutput *output = find_output(monitor, &adapter);
	IDXGIOutput1 *output1 = NULL;
	IDXGIDevice1 *dxgi = NULL;
	DXGI_OUTDUPL_DESC d;
	HRESULT hr = E_FAIL;

	if (output)
		hr = D3D11CreateDevice((IDXGIAdapter *)adapter, D3D_DRIVER_TYPE_UNKNOWN, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT, NULL, 0,
				       D3D11_SDK_VERSION, &c->device, NULL, &c->ctx);
	if (SUCCEEDED(hr) && SUCCEEDED(ID3D11Device_QueryInterface(c->device, &IID_IDXGIDevice1, (void **)&dxgi))) {
		IDXGIDevice1_SetGPUThreadPriority(dxgi, 7); /* otherwise a busy game delays every picture */
		IDXGIDevice1_SetMaximumFrameLatency(dxgi, 1);
		RELEASE(dxgi);
	}
	if (SUCCEEDED(hr))
		hr = IDXGIOutput_QueryInterface(output, &IID_IDXGIOutput1, (void **)&output1);
	if (SUCCEEDED(hr))
		hr = IDXGIOutput1_DuplicateOutput(output1, (IUnknown *)c->device, &c->dup);
	RELEASE(output1);
	RELEASE(output);
	RELEASE(adapter);
	if (FAILED(hr)) {
		SetLastError(hr);
		return 0;
	}
	IDXGIOutputDuplication_GetDesc(c->dup, &d);
	if (d.Rotation > DXGI_MODE_ROTATION_IDENTITY) {
		SetLastError(E_NOTIMPL); /* delivered unrotated; GDI does it right */
		return 0;
	}
	c->screen_w = d.ModeDesc.Width;
	c->screen_h = d.ModeDesc.Height;
	hr = make_texture(c, c->screen_w, c->screen_h, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, NULL, &c->screen);
	if (SUCCEEDED(hr))
		hr = make_texture(c, c->width, c->height, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, NULL, &c->target);
	if (SUCCEEDED(hr))
		hr = make_texture(c, c->width, c->height, D3D11_USAGE_STAGING, 0, NULL, &c->staging);
	if (SUCCEEDED(hr))
		hr = ID3D11Device_CreateShaderResourceView(c->device, (ID3D11Resource *)c->screen, NULL, &c->screen_view);
	if (SUCCEEDED(hr))
		hr = ID3D11Device_CreateRenderTargetView(c->device, (ID3D11Resource *)c->target, NULL, &c->target_view);
	if (FAILED(hr) || !make_shaders(c)) {
		SetLastError(FAILED(hr) ? hr : E_FAIL);
		return 0;
	}
	return 1;
}

/* Cursors come in three kinds. All are split into a part that is blended over
   the screen and a part that inverts it (the text cursor, usually). */
static void update_cursor(struct capture *c, UINT size)
{
	DXGI_OUTDUPL_POINTER_SHAPE_INFO info;
	ID3D11Texture2D *tex = NULL;
	uint32_t *over, *invert;
	UINT needed;
	int x, y;

	if (size > c->shape_size) {
		c->shape = realloc(c->shape, size);
		c->shape_size = size;
	}
	if (FAILED(IDXGIOutputDuplication_GetFramePointerShape(c->dup, c->shape_size, c->shape, &needed, &info)))
		return;
	c->cursor_w = info.Width;
	c->cursor_h = info.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME ? info.Height / 2 : info.Height;
	over = calloc(c->cursor_w * c->cursor_h, 4);
	invert = calloc(c->cursor_w * c->cursor_h, 4);
	for (y = 0; y < c->cursor_h; y++)
		for (x = 0; x < c->cursor_w; x++) {
			const uint8_t *row = c->shape + y * info.Pitch;
			uint32_t *o = &over[y * c->cursor_w + x], *v = &invert[y * c->cursor_w + x];

			if (info.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME) {
				int and_bit = row[x / 8] >> (7 - x % 8) & 1;
				int xor_bit = row[c->cursor_h * info.Pitch + x / 8] >> (7 - x % 8) & 1;
				if (!and_bit)
					*o = xor_bit ? 0xffffffff : 0xff000000;
				else if (xor_bit)
					*v = 0xffffffff;
			} else {
				uint32_t p = ((const uint32_t *)row)[x], a = p >> 24;
				if (info.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR) {
					if (!a)
						*o = p | 0xff000000;
					else if (p & 0xffffff)
						*v = 0xffffffff;
				} else { /* the blend state wants premultiplied alpha */
					*o = a << 24 | ((p >> 16 & 255) * a / 255) << 16 | ((p >> 8 & 255) * a / 255) << 8 | (p & 255) * a / 255;
				}
			}
		}
	RELEASE(c->cursor);
	RELEASE(c->cursor_invert);
	if (SUCCEEDED(make_texture(c, c->cursor_w, c->cursor_h, D3D11_USAGE_IMMUTABLE, D3D11_BIND_SHADER_RESOURCE, over, &tex)))
		ID3D11Device_CreateShaderResourceView(c->device, (ID3D11Resource *)tex, NULL, &c->cursor);
	RELEASE(tex);
	if (SUCCEEDED(make_texture(c, c->cursor_w, c->cursor_h, D3D11_USAGE_IMMUTABLE, D3D11_BIND_SHADER_RESOURCE, invert, &tex)))
		ID3D11Device_CreateShaderResourceView(c->device, (ID3D11Resource *)tex, NULL, &c->cursor_invert);
	RELEASE(tex);
	free(over);
	free(invert);
}

static int wait_duplication(struct capture *c, int ms)
{
	DXGI_OUTDUPL_FRAME_INFO info;
	IDXGIResource *res = NULL;
	ID3D11Texture2D *tex = NULL;
	int changed = 0;
	HRESULT hr = IDXGIOutputDuplication_AcquireNextFrame(c->dup, ms, &info, &res);

	if (hr == DXGI_ERROR_WAIT_TIMEOUT)
		return 0;
	if (FAILED(hr))
		return -1;
	if ((info.LastPresentTime.QuadPart || info.AccumulatedFrames || !c->have_picture) &&
	    SUCCEEDED(IDXGIResource_QueryInterface(res, &IID_ID3D11Texture2D, (void **)&tex))) {
		ID3D11DeviceContext_CopyResource(c->ctx, (ID3D11Resource *)c->screen, (ID3D11Resource *)tex);
		RELEASE(tex);
		c->have_picture = 1;
		changed = 1;
	}
	if (info.LastMouseUpdateTime.QuadPart) {
		c->cursor_visible = info.PointerPosition.Visible;
		c->cursor_pos = info.PointerPosition.Position;
		if (info.PointerShapeBufferSize)
			update_cursor(c, info.PointerShapeBufferSize);
		changed = 1;
	}
	RELEASE(res);
	if (FAILED(IDXGIOutputDuplication_ReleaseFrame(c->dup)))
		return -1;
	return changed;
}

/* Draws a texture over x, y, w, h of the screen. */
static void draw(struct capture *c, ID3D11ShaderResourceView *view, ID3D11BlendState *blend, float x, float y, float w, float h)
{
	float out_w = w * c->width / c->screen_w, out_h = h * c->height / c->screen_h;
	struct constants k = {
		{x / c->screen_w * 2 - 1, 1 - y / c->screen_h * 2, (x + w) / c->screen_w * 2 - 1, 1 - (y + h) / c->screen_h * 2},
		{1 / out_w, 1 / out_h},
		{max(1, min(8, (int)ceilf(w / out_w))), max(1, min(8, (int)ceilf(h / out_h)))},
	};

	ID3D11DeviceContext_UpdateSubresource(c->ctx, (ID3D11Resource *)c->constants, 0, NULL, &k, 0, 0);
	ID3D11DeviceContext_OMSetBlendState(c->ctx, blend, NULL, 0xffffffff);
	ID3D11DeviceContext_PSSetShaderResources(c->ctx, 0, 1, &view);
	ID3D11DeviceContext_Draw(c->ctx, 4, 0);
}

static int read_duplication(struct capture *c, AVFrame *frame)
{
	D3D11_VIEWPORT vp = {0, 0, (float)c->width, (float)c->height, 0, 1};
	ID3D11ShaderResourceView *none = NULL;
	D3D11_MAPPED_SUBRESOURCE map;
	const uint8_t *src[1];
	int pitch[1];

	ID3D11DeviceContext_IASetPrimitiveTopology(c->ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
	ID3D11DeviceContext_VSSetShader(c->ctx, c->vs, NULL, 0);
	ID3D11DeviceContext_PSSetShader(c->ctx, c->ps, NULL, 0);
	ID3D11DeviceContext_VSSetConstantBuffers(c->ctx, 0, 1, &c->constants);
	ID3D11DeviceContext_PSSetConstantBuffers(c->ctx, 0, 1, &c->constants);
	ID3D11DeviceContext_PSSetSamplers(c->ctx, 0, 1, &c->sampler);
	ID3D11DeviceContext_RSSetViewports(c->ctx, 1, &vp);
	ID3D11DeviceContext_OMSetRenderTargets(c->ctx, 1, &c->target_view, NULL);
	draw(c, c->screen_view, NULL, 0, 0, (float)c->screen_w, (float)c->screen_h);
	if (c->cursor_visible) {
		float x = (float)c->cursor_pos.x, y = (float)c->cursor_pos.y;
		if (c->cursor)
			draw(c, c->cursor, c->blend_over, x, y, (float)c->cursor_w, (float)c->cursor_h);
		if (c->cursor_invert)
			draw(c, c->cursor_invert, c->blend_invert, x, y, (float)c->cursor_w, (float)c->cursor_h);
	}
	ID3D11DeviceContext_PSSetShaderResources(c->ctx, 0, 1, &none);
	ID3D11DeviceContext_CopyResource(c->ctx, (ID3D11Resource *)c->staging, (ID3D11Resource *)c->target);
	if (FAILED(ID3D11DeviceContext_Map(c->ctx, (ID3D11Resource *)c->staging, 0, D3D11_MAP_READ, 0, &map)))
		return 0;
	src[0] = map.pData;
	pitch[0] = map.RowPitch;
	sws_scale(c->sws, src, pitch, 0, c->height, frame->data, frame->linesize);
	ID3D11DeviceContext_Unmap(c->ctx, (ID3D11Resource *)c->staging, 0);
	return 1;
}

static void close_duplication(struct capture *c)
{
	RELEASE(c->cursor);
	RELEASE(c->cursor_invert);
	RELEASE(c->blend_over);
	RELEASE(c->blend_invert);
	RELEASE(c->constants);
	RELEASE(c->sampler);
	RELEASE(c->vs);
	RELEASE(c->ps);
	RELEASE(c->screen_view);
	RELEASE(c->target_view);
	RELEASE(c->screen);
	RELEASE(c->target);
	RELEASE(c->staging);
	RELEASE(c->dup);
	RELEASE(c->ctx);
	RELEASE(c->device);
	free(c->shape);
	c->shape = NULL;
	c->shape_size = 0;
}

/* ---- GDI ---- */

static int open_gdi(struct capture *c)
{
	BITMAPINFO info = {.bmiHeader = {.biSize = sizeof(info.bmiHeader), .biWidth = c->rect.right - c->rect.left,
					 .biHeight = -(c->rect.bottom - c->rect.top), .biPlanes = 1, .biBitCount = 32}};

	c->screen_w = c->rect.right - c->rect.left;
	c->screen_h = c->rect.bottom - c->rect.top;
	c->screen_dc = GetDC(NULL);
	c->dc = CreateCompatibleDC(c->screen_dc);
	c->bitmap = CreateDIBSection(c->dc, &info, DIB_RGB_COLORS, (void **)&c->pixels, NULL, 0);
	if (!c->bitmap)
		return 0;
	c->old_bitmap = SelectObject(c->dc, c->bitmap);
	return 1;
}

static int read_gdi(struct capture *c, AVFrame *frame)
{
	const uint8_t *src[1] = {c->pixels};
	const int pitch[1] = {c->screen_w * 4};
	CURSORINFO cursor = {.cbSize = sizeof(cursor)};
	ICONINFO icon;

	if (!BitBlt(c->dc, 0, 0, c->screen_w, c->screen_h, c->screen_dc, c->rect.left, c->rect.top, SRCCOPY | CAPTUREBLT))
		return 0;
	if (GetCursorInfo(&cursor) && cursor.flags & CURSOR_SHOWING && GetIconInfo(cursor.hCursor, &icon)) {
		DrawIconEx(c->dc, cursor.ptScreenPos.x - c->rect.left - icon.xHotspot, cursor.ptScreenPos.y - c->rect.top - icon.yHotspot,
			   cursor.hCursor, 0, 0, 0, NULL, DI_NORMAL);
		DeleteObject(icon.hbmMask);
		if (icon.hbmColor)
			DeleteObject(icon.hbmColor);
	}
	GdiFlush();
	sws_scale(c->sws, src, pitch, 0, c->screen_h, frame->data, frame->linesize);
	return 1;
}

/* ---- test pictures ---- */

/* Moving rings: coarse ones for tests, and for the speed test ones with fine
   detail everywhere, which is hard to encode and so uses up the bit rate. */
static int read_test(struct capture *c, AVFrame *frame)
{
	int x, y, t = c->tick++, kx, ky, kt;

	kx = c->source == SOURCE_SPEED ? 60 : 12;
	ky = c->source == SOURCE_SPEED ? 40 : 12;
	kt = c->source == SOURCE_SPEED ? 9 : 2;
	for (y = 0; y < c->height; y++) {
		int dy = y - c->height / 2;
		for (x = 0; x < c->width; x++) {
			int dx = x - c->width / 2;
			frame->data[0][y * frame->linesize[0] + x] =
				c->sine[(kx * dx * dx / (2 * c->width) + ky * dy * dy / (2 * c->height) + kt * t) & 255];
		}
	}
	for (y = 0; y < c->height / 2; y++) {
		memset(frame->data[1] + y * frame->linesize[1], 128, c->width / 2);
		memset(frame->data[2] + y * frame->linesize[2], 128, c->width / 2);
	}
	return 1;
}

/* ---- common ---- */

struct capture *capture_open(enum source source, int monitor, int width, int height)
{
	struct capture *c = calloc(1, sizeof(*c));
	struct monitor list[16];
	int i, n, ok = 1, scale_w = width, scale_h = height;

	c->source = source;
	c->width = width;
	c->height = height;
	if (source == SOURCE_TEST || source == SOURCE_SPEED) {
		for (i = 0; i < 256; i++)
			c->sine[i] = (uint8_t)(125.5 + 109 * sin(i * 3.14159265 / 128));
		return c;
	}
	n = list_monitors(list, 16);
	if (!n) {
		free(c);
		return NULL;
	}
	if (monitor >= n)
		monitor = 0;
	c->rect = list[monitor].rect;
	if (source == SOURCE_SCREEN) {
		ok = open_duplication(c, list[monitor].handle);
	} else {
		ok = open_gdi(c);
		scale_w = c->screen_w;
		scale_h = c->screen_h;
	}
	if (ok)
		c->sws = sws_getContext(scale_w, scale_h, AV_PIX_FMT_BGRA, width, height, AV_PIX_FMT_YUV420P,
					scale_w > width ? SWS_AREA : SWS_BICUBIC, NULL, NULL, NULL);
	if (!c->sws) {
		DWORD e = GetLastError();
		capture_close(c);
		SetLastError(e);
		return NULL;
	}
	return c;
}

int capture_wait(struct capture *c, int ms)
{
	RECT r;
	struct monitor list[16];
	int i, n;

	if (c->source == SOURCE_SCREEN)
		return wait_duplication(c, ms);
	if (c->source == SOURCE_GDI && c->tick++ % 60 == 0) { /* has the resolution changed? */
		n = list_monitors(list, 16);
		for (i = 0; i < n; i++) {
			r = list[i].rect;
			if (EqualRect(&r, &c->rect))
				return 1;
		}
		return -1;
	}
	return 1;
}

int capture_read(struct capture *c, AVFrame *frame)
{
	switch (c->source) {
	case SOURCE_SCREEN:
		return c->have_picture && read_duplication(c, frame);
	case SOURCE_GDI:
		return read_gdi(c, frame);
	default:
		return read_test(c, frame);
	}
}

int capture_aspect(const struct capture *c)
{
	if (c->source == SOURCE_SPEED)
		return 0;
	if (c->source == SOURCE_TEST)
		return 1777;
	return c->screen_w * 1000 / c->screen_h;
}

const char *capture_name(const struct capture *c)
{
	static const char *const names[] = {"Desktop Duplication", "GDI", "test picture", "speed test picture"};
	return names[c->source];
}

void capture_close(struct capture *c)
{
	if (!c)
		return;
	close_duplication(c);
	if (c->old_bitmap)
		SelectObject(c->dc, c->old_bitmap);
	if (c->bitmap)
		DeleteObject(c->bitmap);
	if (c->dc)
		DeleteDC(c->dc);
	if (c->screen_dc)
		ReleaseDC(NULL, c->screen_dc);
	sws_freeContext(c->sws);
	free(c);
}
