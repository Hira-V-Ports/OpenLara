#ifndef H_GAPI_HV
#define H_GAPI_HV
// gapi_hv.h -- OpenLara's graphics for Hira-V: the game's GAPI, in place of
// gapi/sw.h (core.h includes this for _OS_HIRAV), over the rasterizer in
// hirav/raster.cpp (Hira-V; not part of OpenLara).
//
// The game draws as it would on any fixed-function GPU (FFP: the PSP's and the old
// software renderer's path) -- 8-bit texture tiles, render states, a model matrix
// and up to four lights per draw. Each draw (DIP) is done here up to the pixels:
//
//   every vertex   transformed by viewport x view-projection x model, and lit by
//                  the FFP model gapi/sw.h used -- the vertex's static light times
//                  the ambient, plus each dynamic light's lambert and falloff, faded
//                  to black past SW_FOG_START (Tomb Raider's depth cue)
//   every face     clipped against the near plane (and a guard band, only when a
//                  vertex is far outside the screen), culled by its winding, and
//                  set up as planes (raster.h) -- 1/w, u/w, v/w perspective-correct,
//                  the light and the colour screen-linear
//
// and appended to the frame's list with the state it was drawn under. The list is
// drawn at endFrame by the frontend's threads at once (plat_parallel), each into
// bands of rows of its own, so the picture is the one a single thread would draw.
//
// What the old renderer could not draw and this does: RGBA textures (the title's
// picture, the video's frames, the black and white textures), depth, alpha and
// blending, faces that cross the near plane (they were dropped whole), the
// trapezoid warp of room quads (the GL path's projective texCoord.zw), and the
// light without the shading table's 32 steps (Frame::shade, from the level's own
// table: initPalette).
#include "core.h"
#include "raster.h"
#include "plat.h"

#define PROFILE_MARKER(title)
#define PROFILE_LABEL(id, name, label)
#define PROFILE_TIMING(time)

#define COLOR_FMT_888
#define CONV_COLOR(r,g,b) (0xFF000000u | (uint32(b) << 16) | (uint32(g) << 8) | uint32(r))

#define SW_MAX_DIST  (20.0f * 1024.0f)
#define SW_FOG_START (12.0f * 1024.0f)

namespace GAPI {

    using namespace Core;

    typedef ::Vertex Vertex;
    typedef uint32   ColorSW;

    // What the game's shader cache last bound (cache.h, HIRAV): the pass and the
    // kind of geometry -- the trapezoid warp is room and model faces' alone (a
    // sprite's texCoord.zw is its corner's offset, not a warp).
    int shaderPass = 0, shaderType = 0;

    ColorSW *swPalette;
    ColorSW swPaletteColor[256];
    ColorSW swPaletteWater[256];
    ColorSW swPaletteGray[256];
    bool    swShading = true;
    Tile8   *curTile;
    // THE LIT PALETTES (raster.h): each palette (colour, water, gray) at the 64 light
    // levels, shaded by the level's own curve or not at all (setShading(false)):
    // swLit[palette][shaded], each ra::kLevels x 256, built by initPalette.
    uint32  *swLit[3][2];

    uint8 ambient;
    int32 lightsCount;

    struct LightSW {
        float intensity;
        vec3  pos;
        float radius;
    } lights[MAX_LIGHTS], lightsRel[MAX_LIGHTS];

// Shader: the FFP has none
    struct Shader {
        void init(Pass pass, int type, int *def, int defCount) {}
        void deinit() {}
        void bind() {}
        void setParam(UniformType uType, const vec4  &value, int count = 1) {}
        void setParam(UniformType uType, const mat4  &value, int count = 1) {}
    };

// Texture: RGBA8888 in memory, or a proxy whose tiles are bound one at a time
    struct Texture {
        uint8      *memory;
        int        width, height, origWidth, origHeight;
        TexFormat  fmt;
        uint32     opt;

        Texture(int width, int height, int depth, uint32 opt) : memory(0), width(width), height(height), origWidth(width), origHeight(height), fmt(FMT_RGBA), opt(opt) {}

        void init(void *data) {
            ASSERT((opt & OPT_PROXY) == 0);
            opt &= ~(OPT_CUBEMAP | OPT_MIPMAPS);
            memory = new uint8[width * height * 4];
            if (data)
                update(data);
            else
                memset(memory, 0, width * height * 4);
        }

        void deinit() {
            if (memory) delete[] memory;
        }

        void generateMipMap() {}

        void update(void *data) {
            memcpy(memory, data, width * height * 4);
        }

        void bind(int sampler) {
            Core::active.textures[sampler] = this;
            if (!this || (opt & OPT_PROXY)) return;
            curTile = NULL;
        }

        void bindTileIndices(Tile8 *tile) {
            curTile = tile;
        }

        void unbind(int sampler) {}

        void setFilterQuality(int value) {
            if (value > Settings::LOW)
                opt &= ~OPT_NEAREST;
            else
                opt |= OPT_NEAREST;
        }
    };

// Mesh: the game's vertices and indices, kept as they are
    struct Mesh {
        Index        *iBuffer;
        GAPI::Vertex *vBuffer;
        int          iCount;
        int          vCount;
        bool         dynamic;

        Mesh(bool dynamic) : iBuffer(NULL), vBuffer(NULL), dynamic(dynamic) {}

        void init(Index *indices, int iCount, ::Vertex *vertices, int vCount, int aCount) {
            this->iCount = iCount;
            this->vCount = vCount;
            iBuffer = new Index[iCount];
            vBuffer = new Vertex[vCount];
            update(indices, iCount, vertices, vCount);
        }

        void deinit() {
            delete[] iBuffer;
            delete[] vBuffer;
        }

        void update(Index *indices, int iCount, ::Vertex *vertices, int vCount) {
            if (indices)  memcpy(iBuffer, indices, iCount * sizeof(indices[0]));
            if (vertices) memcpy(vBuffer, vertices, vCount * sizeof(vertices[0]));
        }

        void bind(const MeshRange &range) const {}

        void initNextRange(MeshRange &range, int &aIndex) const {
            range.aIndex = -1;
        }
    };

// ---- state -----------------------------------------------------------------------
    int     cullMode, blendMode;
    bool    depthTest = true, depthWrite = true, alphaTest = false, colorWrite = true;
    bool    offscreen = false;            // a texture is the target: the GL path's effects, not drawn
    ColorSW *swColor;                     // the frontend's picture (ol_render): the window's buffer
    int     swPitch;                      // its pixels a row
    // each drawing thread's band in cache (raster.h): colour and depth, kBandRows rows
    static const int kBandRows = 8;
    uint32  **swScratchColor = NULL;
    float   **swScratchDepth = NULL;
    int     swScratchCount = 0, swScratchWidth = 0;
    short4  swClipRect;                   // the scissor: x0, y0, x1, y1, rows from the top
    short4  swViewport;                   // x, y, w, h, GL's: y from the bottom
    uint32  clearColor = 0xFF000000u;
    bool    rotate90 = false;             // the 3DS's; named by shared code

// ---- the frame's list -------------------------------------------------------------
    ra::Tri *frameTris  = NULL;  int frameTriCount = 0, frameTriCap = 0;
    ra::Cmd *frameCmds  = NULL;  int frameCmdCount = 0, frameCmdCap = 0;

    template <typename T>
    inline T* grow(T *&a, int &cap, int need) {
        if (need > cap) {
            int n = cap ? cap * 2 : 4096;
            while (n < need) n *= 2;
            T *b = new T[n];
            if (a) {
                memcpy(b, a, sizeof(T) * cap);
                delete[] a;
            }
            a = b;
            cap = n;
        }
        return a;
    }

    inline void pushClear(bool color, bool depth) {
        grow(frameCmds, frameCmdCap, frameCmdCount + 1);
        ra::Cmd &c = frameCmds[frameCmdCount++];
        c.kind        = ra::C_CLEAR;
        c.clear_color = color;
        c.clear_depth = depth;
        c.color       = clearColor;
        c.tri         = 0;
    }

    inline ra::Tri &pushTri() {
        grow(frameTris, frameTriCap, frameTriCount + 1);
        grow(frameCmds, frameCmdCap, frameCmdCount + 1);
        ra::Cmd &c = frameCmds[frameCmdCount++];
        c.kind = ra::C_TRI;
        c.clear_color = c.clear_depth = 0;
        c.color = 0;
        c.tri   = frameTriCount;
        return frameTris[frameTriCount++];
    }

    // The list drawn: by plat_parallel's threads, a band of rows each.
    struct Flush {
        ra::Frame frame;
        int       bands;
    };

    void drawBand(void *ctx, int part, int worker) {
        Flush &fl = *static_cast<Flush*>(ctx);
        const int y0 = part * fl.frame.band_rows;
        int y1 = y0 + fl.frame.band_rows;
        if (y1 > fl.frame.height) y1 = fl.frame.height;
        if (y0 < y1) ra::draw_band(fl.frame, y0, y1, worker);
    }

    void scratch() {
        const int n = plat_workers();
        if (n == swScratchCount && Core::width == swScratchWidth) return;
        for (int i = 0; i < swScratchCount; i++) {
            delete[] swScratchColor[i];
            delete[] swScratchDepth[i];
        }
        delete[] swScratchColor;
        delete[] swScratchDepth;
        swScratchCount = n;
        swScratchWidth = Core::width;
        swScratchColor = new uint32*[n];
        swScratchDepth = new float*[n];
        for (int i = 0; i < n; i++) {
            swScratchColor[i] = new uint32[kBandRows * Core::width];
            swScratchDepth[i] = new float[kBandRows * Core::width];
        }
    }

    // What reached the rasterizer, every 300 frames: draws by mode and what became of them.
    struct Stats { int frames, dips[4], dropped, tris, culled, clipped, cmds; uint64 frontUs, rasterUs, frameStart; } stats;

    void flush() {
        if (++stats.frames % 300 == 0) {
            char line[200];
            snprintf(line, sizeof(line), "gapi: last frame: draws tile %d flat %d rgba %d none %d; %d triangles (%d culled, %d clipped), %d commands; "
                     "a frame: the list %d us, the pixels %d us",
                     stats.dips[0], stats.dips[1], stats.dips[2], stats.dips[3], frameTriCount, stats.culled, stats.clipped, frameCmdCount,
                     int(stats.frontUs / 300), int(stats.rasterUs / 300));
            plat_log(line);
            snprintf(line, sizeof(line), "gapi: a frame: %d rows of triangles, %d spans, %d pixels covered (%.2f a screen pixel)",
                     int(ra::g_rows / 300), int(ra::g_spans / 300), int(ra::g_span_px / 300),
                     double(ra::g_span_px) / 300.0 / double(Core::width * Core::height));
            plat_log(line);
            ra::g_rows = ra::g_spans = ra::g_span_px = 0;
            stats.frontUs = stats.rasterUs = 0;
        }
        const uint64 t0 = plat_time_us();
        stats.frontUs += t0 - stats.frameStart;
        memset(stats.dips, 0, sizeof(stats.dips));
        stats.culled = stats.clipped = 0;
        if (!frameCmdCount || !swColor) {
            frameCmdCount = frameTriCount = 0;
            return;
        }
        scratch();
        Flush fl;
        fl.frame.color  = swColor;
        fl.frame.stride = swPitch;
        fl.frame.scolor = swScratchColor;
        fl.frame.sdepth = swScratchDepth;
        fl.frame.width  = Core::width;
        fl.frame.height = Core::height;
        fl.frame.cmds   = frameCmds;
        fl.frame.ncmds  = frameCmdCount;
        fl.frame.tris   = frameTris;
        // bands of 8 rows, many more than threads: a thread that finishes early
        // takes the next, so a band of sky does not leave one idle
        fl.frame.band_rows = kBandRows;
        fl.bands = (Core::height + kBandRows - 1) / kBandRows;
        plat_parallel(drawBand, &fl, fl.bands);
        stats.rasterUs += plat_time_us() - t0;
        frameCmdCount = frameTriCount = 0;
    }

// ---- the device -------------------------------------------------------------------
    void init() {
        LOG("Renderer : %s\n", "Hira-V (perspective-correct, depth, RVV, banded over the harts)");
        support.texNPOT = true;
        for (int p = 0; p < 3; p++)
            for (int s = 0; s < 2; s++) {
                swLit[p][s] = new uint32[ra::kLevels * 256];
                memset(swLit[p][s], 0, sizeof(uint32) * ra::kLevels * 256);
            }
    }

    void deinit() {
        for (int p = 0; p < 3; p++)
            for (int s = 0; s < 2; s++)
                delete[] swLit[p][s];
        for (int i = 0; i < swScratchCount; i++) {
            delete[] swScratchColor[i];
            delete[] swScratchDepth[i];
        }
        delete[] swScratchColor;
        delete[] swScratchDepth;
        delete[] frameTris;
        delete[] frameCmds;
    }

    void resize() {
        swClipRect = short4(0, 0, Core::width, Core::height);
        swViewport = short4(0, 0, Core::width, Core::height);
    }

    inline mat4::ProjRange getProjRange() {
        return mat4::PROJ_ZERO_POS;
    }

    mat4 ortho(float l, float r, float b, float t, float znear, float zfar) {
        mat4 m;
        m.ortho(getProjRange(), l, r, b, t, znear, zfar);
        return m;
    }

    mat4 perspective(float fov, float aspect, float znear, float zfar, float eye) {
        mat4 m;
        m.perspective(getProjRange(), fov, aspect, znear, zfar, eye);
        return m;
    }

    bool beginFrame() {
        stats.frameStart = plat_time_us();
        frameCmdCount = frameTriCount = 0;
        offscreen = false;
        return true;
    }

    void endFrame() {
        flush();
    }

    void resetState() {}

    void bindTarget(Texture *texture, int face) {
        offscreen = texture != NULL;
    }

    void discardTarget(bool color, bool depth) {}

    void copyTarget(Texture *dst, int xOffset, int yOffset, int x, int y, int width, int height) {}

    void setVSync(bool enable) {}

    void waitVBlank() {}

    void clear(bool color, bool depth) {
        if (offscreen || (!color && !depth)) return;
        pushClear(color, depth);
    }

    void setClearColor(const vec4 &color) {
        clearColor = CONV_COLOR(uint32(clamp(color.x * 255.0f, 0.0f, 255.0f)),
                                uint32(clamp(color.y * 255.0f, 0.0f, 255.0f)),
                                uint32(clamp(color.z * 255.0f, 0.0f, 255.0f)));
    }

    void setViewport(const short4 &v) {
        swViewport = v;
    }

    void setScissor(const short4 &s) {
        swClipRect.x = max(0, int(s.x));
        swClipRect.y = max(0, Core::active.viewport.w - (s.y + s.w));
        swClipRect.z = min(Core::width,  s.x + s.z);
        swClipRect.w = min(Core::height, Core::active.viewport.w - s.y);
    }

    void setDepthTest(bool enable)  { depthTest  = enable; }
    void setDepthWrite(bool enable) { depthWrite = enable; }
    void setColorWrite(bool r, bool g, bool b, bool a) { colorWrite = r || g || b; }
    void setAlphaTest(bool enable)  { alphaTest  = enable; }
    void setCullMode(int rsMask)    { cullMode   = rsMask; }
    void setBlendMode(int rsMask)   { blendMode  = rsMask; }
    void setViewProj(const mat4 &mView, const mat4 &mProj) {}
    void setFog(const vec4 &params) {}

    void updateLights(vec4 *lightPos, vec4 *lightColor, int count) {
        ambient = clamp(int32(active.material.y * 255), 0, 255);

        lightsCount = 0;
        for (int i = 0; i < count; i++) {
            if (lightColor[i].w >= 1.0f) {
                continue;
            }
            LightSW &light = lights[lightsCount++];
            vec4 &c = lightColor[i];
            light.intensity = ((c.x + c.y + c.z) / 3.0f) * 255.0f;
            light.pos    = lightPos[i].xyz();
            light.radius = lightColor[i].w;
        }
    }

// ---- a draw -----------------------------------------------------------------------
    // A vertex in clip space (viewport applied: x/w, y/w are pixels), with what is
    // interpolated over the face: texture coordinates and their warp, the light,
    // the colour.
    struct CV {
        float x, y, z, w;
        float u, v, qu, qv;       // texels (TILE) or texture units (RGBA); qu, qv: the warp (1: none)
        float l;                  // 0..255
        float r, g, b, a;         // 0..255
    };

    inline CV lerp(const CV &p, const CV &q, float t) {
        CV o;
        const float *a = &p.x, *b = &q.x;
        float *d = &o.x;
        for (int i = 0; i < int(sizeof(CV) / sizeof(float)); i++) d[i] = a[i] + (b[i] - a[i]) * t;
        return o;
    }

    // The polygon's part on the inside of plane d(v) >= 0 (Sutherland-Hodgman); n in,
    // the new count out. Room for every vertex a plane can add.
    template <typename D>
    int clipPlane(CV *in, int n, CV *out, D dist) {
        int m = 0;
        for (int i = 0; i < n; i++) {
            const CV &a = in[i], &b = in[(i + 1) % n];
            const float da = dist(a), db = dist(b);
            if (da >= 0.0f) out[m++] = a;
            if ((da >= 0.0f) != (db >= 0.0f)) out[m++] = lerp(a, b, da / (da - db));
        }
        return m;
    }

    float lighting(const Vertex &vertex, float depth) {
        float l = float((vertex.light.x * ambient) >> 8);
        if (lightsCount) {
            vec3 coord  = vec3(float(vertex.coord.x), float(vertex.coord.y), float(vertex.coord.z));
            vec3 normal = vec3(float(vertex.normal.x), float(vertex.normal.y), float(vertex.normal.z));
            const float nl = normal.length();
            if (nl > 0.0f) {
                normal = normal * (1.0f / nl);
                for (int i = 0; i < lightsCount; i++) {
                    const LightSW &light = lightsRel[i];
                    vec3 dir = (light.pos - coord) * light.radius;
                    float att = dir.length2();
                    if (att <= 0.0f || att >= 1.0f) continue;
                    float lum = normal.dot(dir) / sqrtf(att);
                    if (lum > 0.0f) l += lum * (1.0f - att) * light.intensity;
                }
            }
        }
        depth -= SW_FOG_START;
        if (depth > 0.0f)
            l *= clamp(1.0f - depth / (SW_MAX_DIST - SW_FOG_START), 0.0f, 1.0f);
        return min(255.0f, l);
    }

    void transformLights() {
        memcpy(lightsRel, lights, sizeof(LightSW) * lightsCount);
        mat4 mModelInv = mModel.inverseOrtho();
        for (int i = 0; i < lightsCount; i++)
            lightsRel[i].pos = mModelInv * lights[i].pos;
    }

    // The plane through three (x, y, f): f at pixel (x, y) is a + bx * x + by * y,
    // pixel centres at +0.5. False if the three are on a line.
    inline void plane(ra::Plane &p, const float *x, const float *y, float f0, float f1, float f2, float invDet) {
        const float dx1 = x[1] - x[0], dy1 = y[1] - y[0], dx2 = x[2] - x[0], dy2 = y[2] - y[0];
        const float d1 = f1 - f0, d2 = f2 - f0;
        p.bx = (d1 * dy2 - d2 * dy1) * invDet;
        p.by = (d2 * dx1 - d1 * dx2) * invDet;
        p.a  = f0 - p.bx * (x[0] - 0.5f) - p.by * (y[0] - 0.5f);
    }

    // The per-draw constants of a face: its mode and where its texels come from.
    struct Draw {
        ra::Mode      mode;
        ra::Blend     blend;
        uint8         flags;
        const void    *tex;
        const uint32  *lit;
        uint16        tw, th;
        bool          warp;
        short4        clip;
    };

    void emit(const Draw &d, const CV &a, const CV &b, const CV &c, uint8 flat) {
        const CV *v[3] = { &a, &b, &c };
        float sx[3], sy[3], iw[3];
        for (int i = 0; i < 3; i++) {
            iw[i] = 1.0f / v[i]->w;
            sx[i] = v[i]->x * iw[i];
            sy[i] = v[i]->y * iw[i];
        }
        const float det = (sx[1] - sx[0]) * (sy[2] - sy[0]) - (sx[2] - sx[0]) * (sy[1] - sy[0]);
        if (fabsf(det) < 1e-6f) { stats.clipped++; return; }

        float minY = min(sy[0], min(sy[1], sy[2])), maxY = max(sy[0], max(sy[1], sy[2]));
        float minX = min(sx[0], min(sx[1], sx[2])), maxX = max(sx[0], max(sx[1], sx[2]));
        int y0 = int(ceilf(minY - 0.5f)), y1 = int(ceilf(maxY - 0.5f));
        y0 = max(y0, int(d.clip.y));
        y1 = min(y1, int(d.clip.w));
        if (y0 >= y1 || ceilf(maxX - 0.5f) <= d.clip.x || ceilf(minX - 0.5f) >= d.clip.z) { stats.clipped++; return; }

        ra::Tri &t = pushTri();
        for (int i = 0; i < 3; i++) {
            const int j = i == 2 ? 0 : i + 1;
            const float dy = sy[j] - sy[i];
            t.x[i]  = sx[i];
            t.y[i]  = sy[i];
            t.s[i]  = dy != 0.0f ? (sx[j] - sx[i]) / dy : 0.0f;
            t.lo[i] = min(sy[i], sy[j]);
            t.hi[i] = max(sy[i], sy[j]);
        }
        t.y0 = int16(y0);  t.y1 = int16(y1);
        t.cx0 = d.clip.x;  t.cy0 = d.clip.y;  t.cx1 = d.clip.z;  t.cy1 = d.clip.w;
        t.mode  = d.mode;
        t.blend = d.blend;
        t.flags = d.flags;
        t.flat  = flat;
        t.tex   = d.tex;
        t.lit   = d.lit;
        t.tw    = d.tw;
        t.th    = d.th;
        const float inv = 1.0f / det;
        plane(t.iw, sx, sy, iw[0], iw[1], iw[2], inv);
        if (d.warp) {
            // the GL path's projective texture: (u * qu) / qu, each axis by its own
            // q, and perspective-correct as everything else: u = (u qu / w) / (qu / w)
            t.flags |= ra::F_WARP;
            plane(t.uw, sx, sy, a.u * a.qu * iw[0], b.u * b.qu * iw[1], c.u * c.qu * iw[2], inv);
            plane(t.vw, sx, sy, a.v * a.qv * iw[0], b.v * b.qv * iw[1], c.v * c.qv * iw[2], inv);
            plane(t.qu, sx, sy, a.qu * iw[0], b.qu * iw[1], c.qu * iw[2], inv);
            plane(t.qv, sx, sy, a.qv * iw[0], b.qv * iw[1], c.qv * iw[2], inv);
        } else {
            plane(t.uw, sx, sy, a.u * iw[0], b.u * iw[1], c.u * iw[2], inv);
            plane(t.vw, sx, sy, a.v * iw[0], b.v * iw[1], c.v * iw[2], inv);
        }
        plane(t.l, sx, sy, a.l, b.l, c.l, inv);
        plane(t.r, sx, sy, a.r, b.r, c.r, inv);
        plane(t.g, sx, sy, a.g, b.g, c.g, inv);
        plane(t.b, sx, sy, a.b, b.b, c.b, inv);
        plane(t.a, sx, sy, a.a, b.a, c.a, inv);
    }

    void DIP(Mesh *mesh, const MeshRange &range) {
        if (offscreen || !swColor) return;

        Draw d;
        const Vertex *vb = mesh->vBuffer + range.vStart;
        const Index  *ib = mesh->iBuffer + range.iStart;

        const bool colored = vb[ib[0]].color.w == 142;
        Texture *tex = (Texture*)Core::active.textures[0];
        if (colored) {
            d.mode = ra::FLAT;
            d.tex  = NULL;
        } else if (curTile) {
            d.mode = ra::TILE;
            d.tex  = curTile->index;
        } else if (tex && tex->memory && !(tex->opt & OPT_PROXY)) {
            d.mode = ra::RGBA;
            d.tex  = tex->memory;
        } else {
            stats.dips[3]++;
            return;
        }
        stats.dips[d.mode]++;
        // the lit palette: the room's palette (setPalette), shaded or not (setShading)
        d.lit  = swLit[swPalette == swPaletteWater ? 1 : swPalette == swPaletteGray ? 2 : 0][swShading ? 1 : 0];
        d.tw   = d.mode == ra::RGBA ? uint16(tex->width)  : 256;
        d.th   = d.mode == ra::RGBA ? uint16(tex->height) : 256;
        switch (blendMode) {
            case RS_BLEND_ALPHA   : d.blend = ra::B_ALPHA;   break;
            case RS_BLEND_ADD     : d.blend = ra::B_ADD;     break;
            case RS_BLEND_MULT    : d.blend = ra::B_MULT;    break;
            case RS_BLEND_PREMULT : d.blend = ra::B_PREMULT; break;
            default               : d.blend = ra::B_NONE;
        }
        d.flags = (depthTest ? ra::F_DEPTH_TEST : 0) | (depthWrite ? ra::F_DEPTH_WRITE : 0) |
                  (alphaTest ? ra::F_ALPHA_TEST : 0) | (colorWrite ? ra::F_COLOR_WRITE : 0);
        d.clip = swClipRect;
        d.warp = false;
        const bool mayWarp = d.mode != ra::RGBA && shaderType != 0 /* Shader::SPRITE: shader.h comes after this file */ &&
                             (Core::pass == Core::passCompose || Core::pass == Core::passAmbient);

        // viewport x view-projection x model: clip space with x/w, y/w in pixels
        const short4 &vp = swViewport;
        mat4 swMatrix;
        swMatrix.viewport(float(vp.x), float(Core::height - vp.y), float(vp.z), -float(vp.w), 0.0f, 1.0f);
        swMatrix = swMatrix * mViewProj * mModel;

        transformLights();
        const float alphaMat = clamp(active.material.w, 0.0f, 1.0f);

        // the range's vertices, each transformed once
        static CV  *cache   = NULL;
        static int *stamp   = NULL;
        static int cacheCap = 0, generation = 0;
        int maxIndex = 0;
        for (int i = 0; i < range.iCount; i++) maxIndex = max(maxIndex, int(ib[i]));
        if (maxIndex + 1 > cacheCap) {
            delete[] cache;
            delete[] stamp;
            cacheCap = max(maxIndex + 1, cacheCap * 2);
            cache = new CV[cacheCap];
            stamp = new int[cacheCap];
            memset(stamp, 0, sizeof(int) * cacheCap);
            generation = 0;
        }
        ++generation;

        auto vertexAt = [&](int index) -> const CV& {
            CV &o = cache[index];
            if (stamp[index] == generation) return o;
            stamp[index] = generation;
            const Vertex &v = vb[index];
            vec4 c = swMatrix * vec4(float(v.coord.x), float(v.coord.y), float(v.coord.z), 1.0f);
            o.x = c.x;  o.y = c.y;  o.z = c.z;  o.w = c.w;
            if (d.mode == ra::RGBA) {
                o.u = float(v.texCoord.x) * (1.0f / 32767.0f) * float(d.tw);
                o.v = float(v.texCoord.y) * (1.0f / 32767.0f) * float(d.th);
            } else {
                o.u = float(v.texCoord.x) + 0.5f;     // texel centres: the corners are the first and last texels
                o.v = float(v.texCoord.y) + 0.5f;
            }
            o.qu = (v.texCoord.z > 0) ? float(v.texCoord.z) * (1.0f / 32767.0f) : 1.0f;
            o.qv = (v.texCoord.w > 0) ? float(v.texCoord.w) * (1.0f / 32767.0f) : 1.0f;
            if (d.mode == ra::RGBA) {
                o.l = 255.0f;
                o.r = float(v.light.x);  o.g = float(v.light.y);  o.b = float(v.light.z);
                o.a = float(v.light.w) * alphaMat;
            } else {
                o.l = swShading ? lighting(v, c.w) : 255.0f;    // unshaded: swLit[][0], the palette as it is
                o.r = o.g = o.b = 255.0f;
                o.a = float(v.light.w) * alphaMat;
            }
            return o;
        };

        const short4 clip = d.clip;
        for (int i = 0; i + 2 < range.iCount; i += 3) {
            const CV &a = vertexAt(ib[i]), &b = vertexAt(ib[i + 1]), &c = vertexAt(ib[i + 2]);
            // past the fog, or behind: nothing to draw
            if (a.w > SW_MAX_DIST && b.w > SW_MAX_DIST && c.w > SW_MAX_DIST && d.mode != ra::RGBA) continue;
            if (a.z < 0.0f && b.z < 0.0f && c.z < 0.0f) continue;

            CV poly[2][12];
            int n = 3;
            poly[0][0] = a;  poly[0][1] = b;  poly[0][2] = c;
            int cur = 0;
            // the near plane: z >= 0 (PROJ_ZERO_POS), and w kept positive
            if (a.z < 0.0f || b.z < 0.0f || c.z < 0.0f || a.w <= 0.0f || b.w <= 0.0f || c.w <= 0.0f) {
                n = clipPlane(poly[cur], n, poly[cur ^ 1], [](const CV &p) { return p.z; });
                cur ^= 1;
                if (n < 3) continue;
                n = clipPlane(poly[cur], n, poly[cur ^ 1], [](const CV &p) { return p.w - 1e-3f; });
                cur ^= 1;
                if (n < 3) continue;
            }
            // a guard band 4096 pixels past the scissor: only for faces that need it
            const float G = 4096.0f;
            bool far = false;
            for (int k = 0; k < n && !far; k++) {
                const CV &p = poly[cur][k];
                far = p.x < (clip.x - G) * p.w || p.x > (clip.z + G) * p.w ||
                      p.y < (clip.y - G) * p.w || p.y > (clip.w + G) * p.w;
            }
            if (far) {
                const float x0 = clip.x - G, x1 = clip.z + G, y0 = clip.y - G, y1 = clip.w + G;
                n = clipPlane(poly[cur], n, poly[cur ^ 1], [x0](const CV &p) { return p.x - x0 * p.w; }); cur ^= 1; if (n < 3) continue;
                n = clipPlane(poly[cur], n, poly[cur ^ 1], [x1](const CV &p) { return x1 * p.w - p.x; }); cur ^= 1; if (n < 3) continue;
                n = clipPlane(poly[cur], n, poly[cur ^ 1], [y0](const CV &p) { return p.y - y0 * p.w; }); cur ^= 1; if (n < 3) continue;
                n = clipPlane(poly[cur], n, poly[cur ^ 1], [y1](const CV &p) { return y1 * p.w - p.y; }); cur ^= 1; if (n < 3) continue;
            }

            // the winding, on the screen (y down): the game culls front faces by default
            const CV *p = poly[cur];
            float area = 0.0f;
            for (int k = 0; k < n; k++) {
                const CV &s = p[k], &t = p[(k + 1) % n];
                area += (s.x / s.w) * (t.y / t.w) - (t.x / t.w) * (s.y / s.w);
            }
            if ((cullMode == RS_CULL_FRONT && area < 0.0f) || (cullMode == RS_CULL_BACK && area > 0.0f)) {
                stats.culled++;
                continue;
            }

            // a warped face: its q differ (a trapezoid's); else the plain perspective path
            Draw dd = d;
            dd.warp = mayWarp && (fabsf(p[0].qu - 1.0f) > 1e-3f || fabsf(p[0].qv - 1.0f) > 1e-3f ||
                                  fabsf(p[1].qu - p[0].qu) > 1e-3f || fabsf(p[1].qv - p[0].qv) > 1e-3f ||
                                  fabsf(p[2].qu - p[0].qu) > 1e-3f || fabsf(p[2].qv - p[0].qv) > 1e-3f);
            const uint8 flat = colored ? vb[ib[i]].color.x : 0;
            for (int k = 1; k + 1 < n; k++)
                emit(dd, p[0], p[k], p[k + 1], flat);
        }
    }

    void initPalette(Color24 *palette, uint8 *lightmap) {
        for (uint32 i = 0; i < 256; i++) {
            const Color24 &p = palette[i];
            swPaletteColor[i] = CONV_COLOR(p.r, p.g, p.b);
            swPaletteWater[i] = CONV_COLOR((uint32(p.r) * 150) >> 8, (uint32(p.g) * 230) >> 8, (uint32(p.b) * 230) >> 8);
            swPaletteGray[i]  = CONV_COLOR((i * 57) >> 8, (i * 29) >> 8, (i * 112) >> 8);
        }
        // THE LIGHT'S CURVE, from the level's own shading table: how bright each of
        // its 32 levels leaves the palette, on average (by luminance, over the
        // colours bright enough to measure), and between the levels a straight line
        float level[32];
        for (int L = 0; L < 32; L++) {
            float sumIn = 0.0f, sumOut = 0.0f;
            for (int i = 1; i < 256; i++) {
                const Color24 &a = palette[i], &b = palette[lightmap[L * 256 + i]];
                const float la = 0.299f * a.r + 0.587f * a.g + 0.114f * a.b;
                if (la < 24.0f) continue;
                sumIn  += la;
                sumOut += 0.299f * b.r + 0.587f * b.g + 0.114f * b.b;
            }
            level[L] = sumIn > 0.0f ? sumOut / sumIn : 1.0f;
        }
        // the lit palettes: light l (0..255) is the table's level l >> 2 (its middle,
        // l = 4 L + 1.5), mapped as the old renderer did -- light 255 is the shading
        // table's level 0, each of its levels 8 of light -- and between its levels a
        // straight line
        const ColorSW *pals[3] = { swPaletteColor, swPaletteWater, swPaletteGray };
        for (int L = 0; L < ra::kLevels; L++) {
            const float light = float(L) * 4.0f + 1.5f;
            const float f = (255.0f - light) / 8.0f;
            const int   i = min(30, int(f));
            const float k = level[i] + (level[i + 1] - level[i]) * (f - float(i));
            const uint32 m = uint32(clamp(k * 256.0f + 0.5f, 0.0f, 1023.0f));
            for (int p = 0; p < 3; p++)
                for (int c = 0; c < 256; c++) {
                    const uint32 src = pals[p][c];
                    const uint32 r = min(255u, ((src & 0xFF) * m) >> 8);
                    const uint32 g = min(255u, (((src >> 8) & 0xFF) * m) >> 8);
                    const uint32 b = min(255u, (((src >> 16) & 0xFF) * m) >> 8);
                    swLit[p][1][L * 256 + c] = 0xFF000000u | (b << 16) | (g << 8) | r;
                    swLit[p][0][L * 256 + c] = src;
                }
        }
        char line[160];
        snprintf(line, sizeof(line), "gapi: the shading table's levels 0, 8, 16, 24, 31: %.2f %.2f %.2f %.2f %.2f",
                 level[0], level[8], level[16], level[24], level[31]);
        plat_log(line);

        swPalette = swPaletteColor;
    }

    void setPalette(ColorSW *palette) {
        swPalette = palette;
    }

    void setShading(bool enabled) {
        swShading = enabled;
    }

    vec4 copyPixel(int x, int y) {
        if (!swColor || x < 0 || y < 0 || x >= Core::width || y >= Core::height) return vec4(0.0f);
        const uint32 c = swColor[y * swPitch + x];
        return vec4(float(c & 0xFF), float((c >> 8) & 0xFF), float((c >> 16) & 0xFF), 255.0f) * (1.0f / 255.0f);
    }
}

#endif
