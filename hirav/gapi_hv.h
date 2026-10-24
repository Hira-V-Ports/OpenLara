#ifndef H_GAPI_HV
#define H_GAPI_HV
// gapi_hv.h -- OpenLara's graphics for Hira-V: the game's GAPI, in place of
// gapi/sw.h (core.h includes this for _OS_HIRAV), over the rasterizer in
// hirav/raster.cpp (Hira-V; not part of OpenLara).
//
// The game draws as it would on any fixed-function GPU (FFP: the PSP's and the old
// software renderer's path) -- 8-bit texture tiles, render states, a model matrix
// and up to four lights per draw. A frame goes through three steps:
//
//   RECORDED   each draw (DIP) as it comes, on the game's thread: its geometry
//              (referenced; a dynamic mesh's, which the game rewrites between draws,
//              copied), and the state it was drawn under -- the matrix, the lights and
//              the eye in the model's space, the material, the fog, the texture, the
//              render states -- and each clear between them
//   PREPARED   at endFrame, by every drawing thread at once (plat_parallel), a draw
//              each in turn: every vertex transformed by viewport x view-projection
//              x model; every face rejected off the screen or facing away, from the
//              positions alone; the rest lit as the game's GL shaders light them
//              (shade()), clipped against the near plane (and a guard band only when
//              needed), and set up as planes (raster.h). Each thread's faces go to a
//              list of its own
//   DRAWN      the commands stitched back in the game's order, then drawn by the
//              threads in bands of rows (raster.cpp), so the picture is the one a
//              single thread would draw
//
// What the old renderer could not draw and this does: RGBA textures (the title's
// picture, the video's frames, the black and white textures), depth, alpha and
// blending, faces that cross the near plane (they were dropped whole), the
// trapezoid warp of room quads (the GL path's projective texCoord.zw), the GL
// path's light and fog, and without the shading table's 32 steps.
#include "core.h"
#include "raster.h"
#include "plat.h"

#define PROFILE_MARKER(title)
#define PROFILE_LABEL(id, name, label)
#define PROFILE_TIMING(time)

#define COLOR_FMT_888
#define CONV_COLOR(r,g,b) (0xFF000000u | (uint32(b) << 16) | (uint32(g) << 8) | uint32(r))


namespace GAPI {

    using namespace Core;

    typedef ::Vertex Vertex;
    typedef uint32   ColorSW;

    // What the game's shader cache last bound (cache.h, HIRAV): the pass and the
    // kind of geometry -- the trapezoid warp is room and model faces' alone (a
    // sprite's texCoord.zw is its corner's offset, not a warp).
    int shaderPass = 0, shaderType = 0;

    template <typename T>
    inline T* grow(T *&a, int &cap, int need) {
        if (need > cap) {
            int n = cap ? cap * 2 : 1024;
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

    ColorSW *swPalette;
    ColorSW swPaletteColor[256];
    ColorSW swPaletteWater[256];
    ColorSW swPaletteGray[256];
    bool    swShading = true;
    Tile8   *curTile;
    // THE TILES' MIP CHAINS (raster.h): each tile the game binds, as RGBA8888 in the
    // level's colours and halved down to 1 x 1, made the first time it is drawn and
    // kept until the next level's palette (initPalette). A water room's tint and the
    // light are the rasterizer's, per pixel.
    struct TileMip { const Tile8 *tile; uint64_t *mem; ra::Mip mip; };
    TileMip *swMips = NULL;  int swMipCount = 0, swMipCap = 0, swMipLast = 0;

    const ra::Mip *mipOf(const Tile8 *tile) {
        if (swMipLast < swMipCount && swMips[swMipLast].tile == tile) return &swMips[swMipLast].mip;
        for (int i = 0; i < swMipCount; i++)
            if (swMips[i].tile == tile) { swMipLast = i; return &swMips[i].mip; }
        grow(swMips, swMipCap, swMipCount + 1);
        TileMip &m = swMips[swMipCount];
        m.tile = tile;
        m.mem  = new uint64_t[ra::kMipTexels];
        ra::make_mip(m.mip, m.mem, tile->index, swPaletteColor);
        swMipLast = swMipCount++;
        return &m.mip;
    }

    // Every tile's mip chain at once, as the level loads, on all the drawing threads
    // (made as a tile is first drawn instead, a new one stopped the game for it)
    struct PrepareTiles { const Tile8 *tiles; int first; };
    void prepareTile(void *ctx, int part, int worker) {
        (void)worker;
        PrepareTiles &p = *static_cast<PrepareTiles*>(ctx);
        TileMip &m = swMips[p.first + part];
        ra::make_mip(m.mip, m.mem, m.tile->index, swPaletteColor);
    }
    void prepareTiles(const Tile8 *tiles, int count) {
        PrepareTiles p = { tiles, swMipCount };
        grow(swMips, swMipCap, swMipCount + count);
        for (int i = 0; i < count; i++) {
            TileMip &m = swMips[swMipCount + i];
            m.tile = tiles + i;
            m.mem  = new uint64_t[ra::kMipTexels];
        }
        const uint64 t0 = plat_time_us();
        plat_parallel(prepareTile, &p, count);
        swMipCount += count;
        char line[80];
        snprintf(line, sizeof(line), "gapi: %d tiles' mip chains in %d ms", count, int((plat_time_us() - t0) / 1000));
        plat_log(line);
    }

    void freeMips() {
        for (int i = 0; i < swMipCount; i++) delete[] swMips[i].mem;
        swMipCount = swMipLast = 0;
    }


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
            ra::copy(memory, data, width * height * 4);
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
    vec4    swFog = vec4(0.0f);           // setFog's: rgb the colour, w the density
    bool    rotate90 = false;             // the 3DS's; named by shared code
    const ColorSW *swLastColor = NULL;    // the last frame drawn (flush), and its pitch
    int     swLastPitch = 0;

// ---- the light (shaders/compose.glsl) ------------------------------------------------
    // THE LIGHT, as the game's GL shaders compute it (without shadows), per vertex: a
    // brightness b -- the texture times b -- and a fog factor.
    //   diffuse  the vertex colour x material.x x 2 (a FLASH adds material.w)
    //   light    ENTITY: the ambient (material.y) and all four lights
    //            ROOM:   the vertex's own light and lights 1..3
    //            SPRITE: the vertex's light x the ambient, and lights 1..3 toward the eye
    //            a light: its colour x max(0, n.l) x max(0, 1 - |l|^2), l = (pos - p) x radius
    //   fog      f = exp(-distance x density), the picture mixed toward the fog colour
    // b is carried as the light value 0..255, 128 = 1.0 (the lit palettes are linear:
    // a level's multiplier is its light / 128). Black fog -- most levels -- is folded
    // into b; a coloured one (mist, sand, the water's) is mixed per pixel (ra::F_FOG).
    struct LightSetup {
        int   type;
        float matX, matY, matW;
        vec3  pos[MAX_LIGHTS];
        float radius[MAX_LIGHTS], intensity[MAX_LIGHTS];
        vec3  view;                       // the eye, in the model's space
        float fogDensity;
        bool  fogBlack;
        uint32 fogColor;
    };

    // A draw's lights and eye in the model's space: the vertices need no transform to
    // be lit (the model matrix is rigid: a basis, as the GL path's)
    void setupLighting(LightSetup &ls) {
        mat4 inv = mModel.inverseOrtho();
        for (int i = 0; i < MAX_LIGHTS; i++) {
            ls.pos[i]       = inv * Core::lightPos[i].xyz();
            ls.radius[i]    = Core::lightColor[i].w;
            ls.intensity[i] = (Core::lightColor[i].x + Core::lightColor[i].y + Core::lightColor[i].z) * (1.0f / 3.0f);
        }
        ls.view       = inv * Core::viewPos.xyz();
        ls.type       = shaderType;
        ls.matX       = active.material.x;
        ls.matY       = active.material.y;
        ls.matW       = active.material.w;
        ls.fogDensity = swFog.w;
        ls.fogBlack   = swFog.x < 1.0f / 255.0f && swFog.y < 1.0f / 255.0f && swFog.z < 1.0f / 255.0f;
        ls.fogColor   = CONV_COLOR(uint32(clamp(swFog.x * 255.0f, 0.0f, 255.0f)), uint32(clamp(swFog.y * 255.0f, 0.0f, 255.0f)),
                                   uint32(clamp(swFog.z * 255.0f, 0.0f, 255.0f)));
    }

    inline float lightTerm(const LightSetup &ls, int i, const vec3 &p, const vec3 &n) {
        if (ls.intensity[i] <= 0.0f) return 0.0f;
        const vec3 lv = (ls.pos[i] - p) * ls.radius[i];
        const float att = lv.length2();
        if (att >= 1.0f || att <= 0.0f) return 0.0f;
        const float lum = n.dot(lv) / sqrtf(att);
        return lum > 0.0f ? lum * (1.0f - att) * ls.intensity[i] : 0.0f;
    }

    // e^x for x <= 0, to about 3 digits: 2^(x log2 e), the power of two from the
    // exponent bits and the fraction by a cubic -- the fog needs no more
    inline float fastExp(float x) {
        if (x < -80.0f) return 0.0f;
        const float t = x * 1.44269504f;
        int i = int(t);
        if (float(i) > t) i--;                                  // floor
        const float f = t - float(i);
        const float p = 1.0f + f * (0.6951786f + f * (0.2261198f + f * 0.0781446f));
        union { uint32 u; float v; } e;
        e.u = uint32(i + 127) << 23;
        return p * e.v;
    }

    // A vertex's light (0..255, 128 = 1.0) and fog factor (0..1)
    void shade(const LightSetup &ls, const Vertex &v, bool white, float &l, float &f) {
        const vec3 p = vec3(float(v.coord.x), float(v.coord.y), float(v.coord.z));
        vec3 n = vec3(float(v.normal.x), float(v.normal.y), float(v.normal.z));
        const float nl = n.length();
        n = nl > 0.0f ? n * (1.0f / nl) : vec3(0.0f);
        float dif = (white ? 1.0f : (v.color.x + v.color.y + v.color.z) * (1.0f / 765.0f)) * ls.matX * 2.0f;
        const float vlight = (v.light.x + v.light.y + v.light.z) * (1.0f / 765.0f);
        float L;
        switch (ls.type) {
            case 3 :                      // Shader::ENTITY
                L = ls.matY;
                for (int i = 0; i < MAX_LIGHTS; i++) L += lightTerm(ls, i, p, n);
                break;
            case 2 :                      // Shader::ROOM
                L = vlight;
                for (int i = 1; i < MAX_LIGHTS; i++) L += lightTerm(ls, i, p, n);
                break;
            case 0 : {                    // Shader::SPRITE: lit toward the eye
                vec3 e = ls.view - p;
                const float el = e.length();
                e = el > 0.0f ? e * (1.0f / el) : vec3(0.0f);
                L = vlight * ls.matY;
                for (int i = 1; i < MAX_LIGHTS; i++) L += lightTerm(ls, i, p, e);
                break;
            }
            case 1 :                      // Shader::FLASH: unlit
                dif += ls.matW;
                L = 1.0f;
                break;
            default :
                L = 1.0f;
        }
        float b = dif * L;
        f = 1.0f;
        if (ls.fogDensity > 0.0f) {
            f = fastExp(-(ls.view - p).length() * ls.fogDensity);
            if (ls.fogBlack) { b *= f; f = 1.0f; }
        }
        l = clamp(b * 128.0f, 0.0f, 255.0f);
    }

// ---- the frame: recorded ----------------------------------------------------------
    // The per-draw constants of a face: its mode and where its texels come from.
    struct Draw {
        ra::Mode      mode;
        ra::Blend     blend;
        uint8         flags;
        const void    *tex;
        uint16        tint[3];
        uint16        tw, th;
        bool          warp;
        short4        clip;
    };

    // A draw as recorded: what the face-making needs, all of it fixed at the DIP
    struct Rec {
        Draw          d;
        bool          colored, mayWarp, shading;
        int           cull;
        float         alphaMat;
        mat4          m;                  // viewport x view-projection x model
        LightSetup    ls;
        const Vertex  *vb;                // the range's vertices (vStart applied) and indices,
        const Index   *ib;                // or NULL: in the frame's copy (dynamic meshes), at
        int           vOff, iOff;         // vOff and iOff
        int           iCount, vCount;
        // made by the preparing step: which thread's list, where in it, how many
        int           worker, first, count;
    };

    // The frame in the game's order: a draw (its record) or a clear
    struct Item {
        int    rec;                       // a draw; -1 a clear
        bool   color, depth;
        uint32 clearColor;
    };

    Rec    *frameRecs  = NULL;  int frameRecCount  = 0, frameRecCap  = 0;
    Item   *frameItems = NULL;  int frameItemCount = 0, frameItemCap = 0;
    Vertex *frameVerts = NULL;  int frameVertCount = 0, frameVertCap = 0;   // dynamic meshes' copies
    Index  *frameIdx   = NULL;  int frameIdxCount  = 0, frameIdxCap  = 0;

    inline void pushClear(bool color, bool depth) {
        grow(frameItems, frameItemCap, frameItemCount + 1);
        Item &it = frameItems[frameItemCount++];
        it.rec        = -1;
        it.color      = color;
        it.depth      = depth;
        it.clearColor = clearColor;
    }

// ---- the frame: prepared, by every drawing thread -----------------------------------
    // A vertex in clip space (viewport applied: x/w, y/w are pixels), with what is
    // interpolated over the face: texture coordinates and their warp, the light,
    // the colour.
    struct CV {
        float x, y, z, w;
        float u, v, qu, qv;       // texels (TILE) or texture units (RGBA); qu, qv: the warp (1: none)
        float l;                  // the light, 0..255 (128 = 1.0)
        float f;                  // the fog factor, 0..1 (1: none)
        float r, g, b, a;         // 0..255
        float sx, sy, iw;         // on the screen (x/w, y/w) and 1/w: set with the position when w > 0
    };

    inline CV lerp(const CV &p, const CV &q, float t) {
        CV o;
        const float *a = &p.x, *b = &q.x;
        float *d = &o.x;
        for (int i = 0; i < int(sizeof(CV) / sizeof(float)); i++) d[i] = a[i] + (b[i] - a[i]) * t;
        return o;
    }

    // A vertex's place on the screen and its 1/w, from its clip-space position
    inline void project(CV &o) {
        o.iw = o.w > 0.0f ? 1.0f / o.w : 0.0f;
        o.sx = o.x * o.iw;
        o.sy = o.y * o.iw;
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
            if ((da >= 0.0f) != (db >= 0.0f)) {
                CV &o = out[m++];
                o = lerp(a, b, da / (da - db));
                project(o);
            }
        }
        return m;
    }

    // The plane through three (x, y, f): f at pixel (x, y) is a + bx * x + by * y,
    // pixel centres at +0.5
    inline void plane(ra::Plane &p, const float *x, const float *y, float f0, float f1, float f2, float invDet) {
        const float dx1 = x[1] - x[0], dy1 = y[1] - y[0], dx2 = x[2] - x[0], dy2 = y[2] - y[0];
        const float d1 = f1 - f0, d2 = f2 - f0;
        p.bx = (d1 * dy2 - d2 * dy1) * invDet;
        p.by = (d2 * dx1 - d1 * dx2) * invDet;
        p.a  = f0 - p.bx * (x[0] - 0.5f) - p.by * (y[0] - 0.5f);
    }

    // A drawing thread's own: its faces, its vertex cache, its counts
    struct Worker {
        ra::Tri *tris;  int triCount, triCap;
        CV      *cache; int *stampPos, *stampAttr; int cacheCap, generation;
        int     culled, clipped;
    };
    Worker  *workers = NULL;
    int     workerCount = 0;

    void workersFor(int n) {
        if (n <= workerCount) return;
        Worker *w = new Worker[n];
        memset(w, 0, sizeof(Worker) * n);
        if (workers) {
            memcpy(w, workers, sizeof(Worker) * workerCount);
            delete[] workers;
        }
        workers = w;
        workerCount = n;
    }

    void emit(Worker &wk, const Rec &r, const Draw &d, const CV &a, const CV &b, const CV &c, uint8 flat) {
        const CV *v[3] = { &a, &b, &c };
        float sx[3], sy[3], iw[3];
        for (int i = 0; i < 3; i++) {
            iw[i] = v[i]->iw;
            sx[i] = v[i]->sx;
            sy[i] = v[i]->sy;
        }
        const float det = (sx[1] - sx[0]) * (sy[2] - sy[0]) - (sx[2] - sx[0]) * (sy[1] - sy[0]);
        if (fabsf(det) < 1e-6f) { wk.clipped++; return; }

        float minY = min(sy[0], min(sy[1], sy[2])), maxY = max(sy[0], max(sy[1], sy[2]));
        float minX = min(sx[0], min(sx[1], sx[2])), maxX = max(sx[0], max(sx[1], sx[2]));
        int y0 = int(ceilf(minY - 0.5f)), y1 = int(ceilf(maxY - 0.5f));
        y0 = max(y0, int(d.clip.y));
        y1 = min(y1, int(d.clip.w));
        if (y0 >= y1 || ceilf(maxX - 0.5f) <= d.clip.x || ceilf(minX - 0.5f) >= d.clip.z) { wk.clipped++; return; }

        grow(wk.tris, wk.triCap, wk.triCount + 1);
        ra::Tri &t = wk.tris[wk.triCount++];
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
        t.flat  = swPaletteColor[flat];
        t.tint[0] = d.tint[0];  t.tint[1] = d.tint[1];  t.tint[2] = d.tint[2];
        t.tex   = d.tex;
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
        // a coloured fog, mixed per pixel: only where it shows
        const LightSetup &ls = r.ls;
        if (d.mode != ra::RGBA && ls.fogDensity > 0.0f && !ls.fogBlack && min(a.f, min(b.f, c.f)) < 0.995f) {
            t.flags |= ra::F_FOG;
            t.fog = ls.fogColor;
            plane(t.f, sx, sy, a.f * 256.0f, b.f * 256.0f, c.f * 256.0f, inv);
        }
        if (d.mode == ra::RGBA) {
            plane(t.r, sx, sy, a.r, b.r, c.r, inv);
            plane(t.g, sx, sy, a.g, b.g, c.g, inv);
            plane(t.b, sx, sy, a.b, b.b, c.b, inv);
        }
        plane(t.a, sx, sy, a.a, b.a, c.a, inv);
    }

    // One recorded draw made into faces, in thread `wk`'s list
    void prepare(Worker &wk, Rec &r) {
        const Vertex *vb = r.vb ? r.vb : frameVerts + r.vOff;
        const Index  *ib = r.ib ? r.ib : frameIdx + r.iOff;
        const Draw   &d  = r.d;

        // THE RANGE'S VERTICES, each done once and in two steps: its position for
        // every triangle that names it, its light and the rest only for a triangle
        // that will be drawn (most are not: off the screen, or facing away)
        if (r.vCount > wk.cacheCap) {
            delete[] wk.cache;
            delete[] wk.stampPos;
            delete[] wk.stampAttr;
            wk.cacheCap  = max(r.vCount, wk.cacheCap * 2);
            wk.cache     = new CV[wk.cacheCap];
            wk.stampPos  = new int[wk.cacheCap];
            wk.stampAttr = new int[wk.cacheCap];
            memset(wk.stampPos, 0, sizeof(int) * wk.cacheCap);
            memset(wk.stampAttr, 0, sizeof(int) * wk.cacheCap);
            wk.generation = 0;
        }
        const int gen = ++wk.generation;
        CV *cache = wk.cache;
        int *stampPos = wk.stampPos, *stampAttr = wk.stampAttr;

        auto posAt = [&](int index) -> const CV& {
            CV &o = cache[index];
            if (stampPos[index] == gen) return o;
            stampPos[index] = gen;
            const Vertex &v = vb[index];
            vec4 c = r.m * vec4(float(v.coord.x), float(v.coord.y), float(v.coord.z), 1.0f);
            o.x = c.x;  o.y = c.y;  o.z = c.z;  o.w = c.w;
            project(o);
            return o;
        };

        auto vertexAt = [&](int index) -> const CV& {
            CV &o = cache[index];
            if (stampAttr[index] == gen) return o;
            stampAttr[index] = gen;
            const Vertex &v = vb[index];
            if (d.mode == ra::RGBA) {
                o.u = float(v.texCoord.x) * (1.0f / 32767.0f) * float(d.tw);
                o.v = float(v.texCoord.y) * (1.0f / 32767.0f) * float(d.th);
            } else {
                o.u = float(v.texCoord.x) + 0.5f;     // texel centres: the corners are the first and last texels
                o.v = float(v.texCoord.y) + 0.5f;
            }
            o.qu = (v.texCoord.z > 0) ? float(v.texCoord.z) * (1.0f / 32767.0f) : 1.0f;
            o.qv = (v.texCoord.w > 0) ? float(v.texCoord.w) * (1.0f / 32767.0f) : 1.0f;
            if (d.mode == ra::RGBA && r.ls.type == 1) {
                // a FLASH's colour, as the GL path's: the vertex colour x material.x x 2
                // + material.w (the blob shadow under a model: a multiply, darkest in
                // the middle)
                o.l = 128.0f;
                o.f = 1.0f;
                const float k = r.ls.matX * 2.0f * (1.0f / 255.0f), add = r.ls.matW;
                o.r = clamp(float(v.color.x) * k + add, 0.0f, 1.0f) * 255.0f;
                o.g = clamp(float(v.color.y) * k + add, 0.0f, 1.0f) * 255.0f;
                o.b = clamp(float(v.color.z) * k + add, 0.0f, 1.0f) * 255.0f;
                o.a = 255.0f;
            } else if (d.mode == ra::RGBA) {
                o.l = 128.0f;
                o.f = 1.0f;
                o.r = float(v.light.x);  o.g = float(v.light.y);  o.b = float(v.light.z);
                o.a = float(v.light.w) * r.alphaMat;
            } else {
                if (r.shading)
                    shade(r.ls, v, d.mode == ra::FLAT || (v.color.x == 255 && v.color.y == 255 && v.color.z == 255), o.l, o.f);
                else {
                    o.l = 128.0f;                       // unshaded: swLit[][0], the palette as it is
                    o.f = 1.0f;
                }
                o.r = o.g = o.b = 255.0f;
                o.a = float(v.light.w) * r.alphaMat;
            }
            return o;
        };

        const short4 clip = d.clip;
        const float cx0 = clip.x, cx1 = clip.z, cy0 = clip.y, cy1 = clip.w;
        for (int i = 0; i + 2 < r.iCount; i += 3) {
            {
                // FIRST THE POSITIONS: behind the eye, past one edge of the scissor,
                // or (in front of the near plane) facing away -- nothing to draw, and
                // nothing to light
                const CV &a = posAt(ib[i]), &b = posAt(ib[i + 1]), &c = posAt(ib[i + 2]);
                if (a.z < 0.0f && b.z < 0.0f && c.z < 0.0f) continue;
                if (a.w > 0.0f && b.w > 0.0f && c.w > 0.0f) {
                    if ((a.x < cx0 * a.w && b.x < cx0 * b.w && c.x < cx0 * c.w) ||
                        (a.x > cx1 * a.w && b.x > cx1 * b.w && c.x > cx1 * c.w) ||
                        (a.y < cy0 * a.w && b.y < cy0 * b.w && c.y < cy0 * c.w) ||
                        (a.y > cy1 * a.w && b.y > cy1 * b.w && c.y > cy1 * c.w)) {
                        wk.clipped++;
                        continue;
                    }
                    if (a.z >= 0.0f && b.z >= 0.0f && c.z >= 0.0f) {
                        const float area = (b.sx - a.sx) * (c.sy - a.sy) - (c.sx - a.sx) * (b.sy - a.sy);
                        if ((r.cull == RS_CULL_FRONT && area < 0.0f) || (r.cull == RS_CULL_BACK && area > 0.0f)) {
                            wk.culled++;
                            continue;
                        }
                    }
                }
            }
            const CV &a = vertexAt(ib[i]), &b = vertexAt(ib[i + 1]), &c = vertexAt(ib[i + 2]);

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

            // the winding, on the screen (y down), of what clipping left: the game culls
            // front faces by default (a face wholly in front was culled above)
            const CV *p = poly[cur];
            if (cur != 0 || n != 3) {
                float area = 0.0f;
                for (int k = 0; k < n; k++) {
                    const CV &s = p[k], &t = p[(k + 1) % n];
                    area += s.sx * t.sy - t.sx * s.sy;
                }
                if ((r.cull == RS_CULL_FRONT && area < 0.0f) || (r.cull == RS_CULL_BACK && area > 0.0f)) {
                    wk.culled++;
                    continue;
                }
            }

            // a warped face: its q differ (a trapezoid's); else the plain perspective path
            Draw dd = d;
            dd.warp = r.mayWarp && (fabsf(p[0].qu - 1.0f) > 1e-3f || fabsf(p[0].qv - 1.0f) > 1e-3f ||
                                    fabsf(p[1].qu - p[0].qu) > 1e-3f || fabsf(p[1].qv - p[0].qv) > 1e-3f ||
                                    fabsf(p[2].qu - p[0].qu) > 1e-3f || fabsf(p[2].qv - p[0].qv) > 1e-3f);
            const uint8 flat = r.colored ? vb[ib[i]].color.x : 0;
            for (int k = 1; k + 1 < n; k++)
                emit(wk, r, dd, p[0], p[k], p[k + 1], flat);
        }
    }

// ---- the frame: drawn ---------------------------------------------------------------
    ra::Cmd *frameCmds = NULL;  int frameCmdCount = 0, frameCmdCap = 0;
    // THE BINS: each band's commands (their indices, in order), band b's from
    // frameBinStart[b] to frameBinStart[b + 1]
    int     *frameBin  = NULL;  int frameBinCap = 0;
    int     *frameBinStart = NULL;  int frameBinStartCap = 0;

    // The steps' shared state: the next draw to prepare; the frame to draw
    struct Flush {
        volatile int next;
        ra::Frame    frame;
        int          bands;
    };

    void prepareSome(void *ctx, int part, int worker) {
        (void)part;
        Flush &fl = *static_cast<Flush*>(ctx);
        Worker &wk = workers[worker];
        // draws taken one at a time (they differ a lot in size): `part` is only a turn
        for (;;) {
            const int k = __atomic_fetch_add(&fl.next, 1, __ATOMIC_ACQ_REL);
            if (k >= frameRecCount) return;
            Rec &r = frameRecs[k];
            r.worker = worker;
            r.first  = wk.triCount;
            prepare(wk, r);
            r.count  = wk.triCount - r.first;
        }
    }

    void drawBand(void *ctx, int part, int worker) {
        Flush &fl = *static_cast<Flush*>(ctx);
        const int y0 = part * fl.frame.band_rows;
        int y1 = y0 + fl.frame.band_rows;
        if (y1 > fl.frame.height) y1 = fl.frame.height;
        if (y0 < y1) ra::draw_band(fl.frame, part, y0, y1, worker);
    }

    // Each command into the bins of the bands it touches (a clear into all), in order
    void binCommands(int bands) {
        grow(frameBinStart, frameBinStartCap, bands + 1);
        int *start = frameBinStart;
        memset(start, 0, sizeof(int) * (bands + 1));
        auto range = [&](const ra::Cmd &c, int &b0, int &b1) {
            if (c.kind != ra::C_TRI) { b0 = 0; b1 = bands - 1; return; }
            const ra::Tri &t = *c.tri;
            const int ylo = max(int(t.y0), int(t.cy0)), yhi = min(int(t.y1), int(t.cy1));
            if (ylo >= yhi) { b0 = 1; b1 = 0; return; }
            b0 = ylo / kBandRows;
            b1 = min(bands - 1, (yhi - 1) / kBandRows);
        };
        for (int i = 0; i < frameCmdCount; i++) {
            int b0, b1;
            range(frameCmds[i], b0, b1);
            for (int b = b0; b <= b1; b++) start[b + 1]++;
        }
        for (int b = 0; b < bands; b++) start[b + 1] += start[b];
        grow(frameBin, frameBinCap, start[bands] + 1);
        // each band's next place
        int *cur = new int[bands];
        memcpy(cur, start, sizeof(int) * bands);
        for (int i = 0; i < frameCmdCount; i++) {
            int b0, b1;
            range(frameCmds[i], b0, b1);
            for (int b = b0; b <= b1; b++) frameBin[cur[b]++] = i;
        }
        delete[] cur;
    }

    void scratch() {
        const int n = plat_workers();
        workersFor(n);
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

    // What the frame was, every 300 frames: draws by mode and what became of them,
    // and the time of each step.
    struct Stats { int frames, dips[4]; uint64 recordUs, prepareUs, rasterUs, frameStart; } stats;

    // THE REPLAY (the `replay` setting: N): the Nth frame drawn again on this thread
    // alone, whole and in parts -- what its pixels, its rows and its bands cost.
    void replay(Flush &fl) {
        static int at = -1;
        if (at < 0) at = plat_setting("replay", 0);
        if (!at || stats.frames + 1 != at) return;
        static const char *what[3] = { "all of it", "no spans", "no triangles" };
        char line[160];
        memset(ra::g_hist, 0, sizeof(ra::g_hist));
        for (int b = 0; b < fl.bands; b++) drawBand(&fl, b, 0);
        snprintf(line, sizeof(line), "gapi: replay, a triangle's pixels in a band: 1 %u, 2-3 %u, 4-7 %u, 8-15 %u, 16-31 %u, 32-63 %u, 64-127 %u, 128-255 %u, 256-511 %u, 512+ %u",
                 ra::g_hist[0], ra::g_hist[1], ra::g_hist[2], ra::g_hist[3], ra::g_hist[4], ra::g_hist[5], ra::g_hist[6], ra::g_hist[7], ra::g_hist[8], ra::g_hist[10]);
        plat_log(line);
        for (int mode = 0; mode < 3; mode++) {
            ra::g_prof = mode;
            const int reps = 20;
            const uint64 t0 = plat_time_us();
            for (int r = 0; r < reps; r++)
                for (int b = 0; b < fl.bands; b++) drawBand(&fl, b, 0);
            const uint64 us = (plat_time_us() - t0) / reps;
            snprintf(line, sizeof(line), "gapi: replay, one thread, %s: %d us", what[mode], int(us));
            plat_log(line);
        }
        ra::g_prof = 0;
        // and whole, without mip-mapping, filtering, or the tiles' texels read
        static const char *how[3] = { "no mipmaps", "no filtering", "no texel reads" };
        for (int v = 0; v < 3; v++) {
            const int mip = ra::g_mip_max;
            const bool filter = ra::g_filter;
            if (v == 0) ra::g_mip_max = 0;
            if (v == 1) ra::g_filter = false;
            if (v == 2) ra::g_fake_tex = true;
            const int reps = 20;
            const uint64 t0 = plat_time_us();
            for (int r = 0; r < reps; r++)
                for (int b = 0; b < fl.bands; b++) drawBand(&fl, b, 0);
            const uint64 us = (plat_time_us() - t0) / reps;
            ra::g_mip_max = mip;
            ra::g_filter = filter;
            ra::g_fake_tex = false;
            snprintf(line, sizeof(line), "gapi: replay, one thread, %s: %d us", how[v], int(us));
            plat_log(line);
        }
    }

    void flush() {
        const uint64 t0 = plat_time_us();
        stats.recordUs += t0 - stats.frameStart;
        if (!frameItemCount || !swColor) {
            frameItemCount = frameRecCount = frameVertCount = frameIdxCount = 0;
            return;
        }
        scratch();
        const int nw = plat_workers();
        for (int i = 0; i < nw; i++) {
            workers[i].triCount = 0;
            workers[i].culled = workers[i].clipped = 0;
        }

        // PREPARED: every thread takes draws until none is left
        Flush fl;
        fl.next = 0;
        plat_parallel(prepareSome, &fl, nw);
        const uint64 t1 = plat_time_us();

        // the commands, stitched back in the game's order
        int tris = 0;
        for (int i = 0; i < frameRecCount; i++) tris += frameRecs[i].count;
        frameCmdCount = 0;
        grow(frameCmds, frameCmdCap, tris + frameItemCount);
        for (int i = 0; i < frameItemCount; i++) {
            const Item &it = frameItems[i];
            if (it.rec < 0) {
                ra::Cmd &c = frameCmds[frameCmdCount++];
                c.kind = ra::C_CLEAR;
                c.clear_color = it.color;
                c.clear_depth = it.depth;
                c.color = it.clearColor;
                c.tri = NULL;
                continue;
            }
            const Rec &r = frameRecs[it.rec];
            const ra::Tri *t = workers[r.worker].tris + r.first;
            for (int k = 0; k < r.count; k++) {
                ra::Cmd &c = frameCmds[frameCmdCount++];
                c.kind = ra::C_TRI;
                c.clear_color = c.clear_depth = 0;
                c.color = 0;
                c.tri = t + k;
            }
        }

        // DRAWN: bands of 8 rows, many more than threads, so a band of sky does not
        // leave one idle; each with its own commands
        fl.bands = (Core::height + kBandRows - 1) / kBandRows;
        binCommands(fl.bands);
        fl.frame.color  = swColor;
        fl.frame.stride = swPitch;
        fl.frame.scolor = swScratchColor;
        fl.frame.sdepth = swScratchDepth;
        fl.frame.width  = Core::width;
        fl.frame.height = Core::height;
        fl.frame.cmds   = frameCmds;
        fl.frame.bin    = frameBin;
        fl.frame.bin_start = frameBinStart;
        fl.frame.band_rows = kBandRows;
        plat_parallel(drawBand, &fl, fl.bands);
        const uint64 t2 = plat_time_us();
        replay(fl);
        stats.prepareUs += t1 - t0;
        stats.rasterUs  += t2 - t1;

        if (++stats.frames % 300 == 0) {
            int culled = 0, clipped = 0;
            for (int i = 0; i < nw; i++) { culled += workers[i].culled; clipped += workers[i].clipped; }
            char line[240];
            snprintf(line, sizeof(line), "gapi: last frame: draws tile %d flat %d rgba %d none %d; %d triangles (%d culled, %d clipped), %d commands",
                     stats.dips[0], stats.dips[1], stats.dips[2], stats.dips[3], tris, culled, clipped, frameCmdCount);
            plat_log(line);
            snprintf(line, sizeof(line), "gapi: a frame: recorded %d us, prepared %d us, drawn %d us",
                     int(stats.recordUs / 300), int(stats.prepareUs / 300), int(stats.rasterUs / 300));
            plat_log(line);
            stats.recordUs = stats.prepareUs = stats.rasterUs = 0;
        }
        memset(stats.dips, 0, sizeof(stats.dips));
        frameItemCount = frameRecCount = frameVertCount = frameIdxCount = frameCmdCount = 0;
        swLastColor = swColor;
        swLastPitch = swPitch;
    }

    // THE INVENTORY'S BACKGROUND (inventory.h prepareBackground, HIRAV): the last
    // frame, as the GL path makes it -- the game's picture in a square texture,
    // blurred twice (filter.glsl's 5 taps, each way) and grayed (luminance times
    // 0.75, 0.75, 1.0) -- so the ring floats over the game, not over black.
    void captureBackground(Texture *dst) {
        if (!dst || !dst->memory) return;
        const int W = dst->width, H = dst->height;
        uint32 *out = (uint32*)dst->memory;
        if (!swLastColor) { memset(out, 0, size_t(W) * H * 4); return; }
        // the picture, scaled to the square (a box over each texel's share of it)
        float *lum = new float[W * H], *tmp = new float[W * H];
        for (int y = 0; y < H; y++) {
            const int sy0 = y * Core::height / H, sy1 = max(sy0 + 1, (y + 1) * Core::height / H);
            for (int x = 0; x < W; x++) {
                const int sx0 = x * Core::width / W, sx1 = max(sx0 + 1, (x + 1) * Core::width / W);
                float sum = 0.0f;
                for (int yy = sy0; yy < sy1; yy++)
                    for (int xx = sx0; xx < sx1; xx++) {
                        const uint32 c = swLastColor[yy * swLastPitch + xx];
                        sum += 0.299f * float(c & 0xFF) + 0.587f * float((c >> 8) & 0xFF) + 0.114f * float((c >> 16) & 0xFF);
                    }
                lum[y * W + x] = sum / float((sx1 - sx0) * (sy1 - sy0));
            }
        }
        // the blur: 5 taps, two passes each way (the GL path blurs once at half this
        // size; twice here at the full one is the same spread)
        static const float wgt[3] = { 0.2270270270f, 0.3162162162f, 0.0702702703f };
        static const int   off[3] = { 0, 1, 3 };
        for (int pass = 0; pass < 2; pass++) {
            for (int y = 0; y < H; y++)
                for (int x = 0; x < W; x++) {
                    float v = lum[y * W + x] * wgt[0];
                    for (int k = 1; k < 3; k++)
                        v += (lum[y * W + clamp(x - off[k], 0, W - 1)] + lum[y * W + clamp(x + off[k], 0, W - 1)]) * wgt[k];
                    tmp[y * W + x] = v;
                }
            for (int y = 0; y < H; y++)
                for (int x = 0; x < W; x++) {
                    float v = tmp[y * W + x] * wgt[0];
                    for (int k = 1; k < 3; k++)
                        v += (tmp[clamp(y - off[k], 0, H - 1) * W + x] + tmp[clamp(y + off[k], 0, H - 1) * W + x]) * wgt[k];
                    lum[y * W + x] = v;
                }
        }
        for (int i = 0; i < W * H; i++) {
            const uint32 g = uint32(clamp(lum[i] * 0.75f, 0.0f, 255.0f)), b = uint32(clamp(lum[i], 0.0f, 255.0f));
            out[i] = CONV_COLOR(g, g, b);
        }
        delete[] lum;
        delete[] tmp;
    }

// ---- the device -------------------------------------------------------------------
    void init() {
        LOG("Renderer : %s\n", "Hira-V (perspective-correct, depth, RVV, prepared and drawn over the harts)");
        support.texNPOT = true;
    }

    void deinit() {
        freeMips();
        delete[] swMips;
        for (int i = 0; i < swScratchCount; i++) {
            delete[] swScratchColor[i];
            delete[] swScratchDepth[i];
        }
        delete[] swScratchColor;
        delete[] swScratchDepth;
        for (int i = 0; i < workerCount; i++) {
            delete[] workers[i].tris;
            delete[] workers[i].cache;
            delete[] workers[i].stampPos;
            delete[] workers[i].stampAttr;
        }
        delete[] workers;
        delete[] frameRecs;
        delete[] frameItems;
        delete[] frameVerts;
        delete[] frameIdx;
        delete[] frameCmds;
        delete[] frameBin;
        delete[] frameBinStart;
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
        frameItemCount = frameRecCount = frameVertCount = frameIdxCount = 0;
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
    void setFog(const vec4 &params) { swFog = params; }

    void updateLights(vec4 *lightPos, vec4 *lightColor, int count) {}     // read at each draw: setupLighting

// ---- a draw: recorded -------------------------------------------------------------
    void DIP(Mesh *mesh, const MeshRange &range) {
        if (offscreen || !swColor || range.iCount < 3) return;

        const Vertex *vb = mesh->vBuffer + range.vStart;
        const Index  *ib = mesh->iBuffer + range.iStart;

        Draw d;
        const bool colored = vb[ib[0]].color.w == 142;
        Texture *tex = (Texture*)Core::active.textures[0];
        if (colored) {
            d.mode = ra::FLAT;
            d.tex  = NULL;
        } else if (curTile) {
            d.mode = ra::TILE;
            d.tex  = mipOf(curTile);
        } else if (tex && tex->memory && !(tex->opt & OPT_PROXY)) {
            d.mode = ra::RGBA;
            d.tex  = tex->memory;
        } else {
            stats.dips[3]++;
            return;
        }
        stats.dips[d.mode]++;
        // the room's palette (setPalette): a water room's, the colours tinted as the
        // GL path's (150, 230, 230 of 256)
        const bool water = swPalette == swPaletteWater && d.mode != ra::RGBA;
        d.tint[0] = water ? 150 : 256;
        d.tint[1] = d.tint[2] = water ? 230 : 256;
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
                  (alphaTest ? ra::F_ALPHA_TEST : 0) | (colorWrite ? ra::F_COLOR_WRITE : 0) | (water ? ra::F_TINT : 0);
        d.clip = swClipRect;
        d.warp = false;

        grow(frameRecs, frameRecCap, frameRecCount + 1);
        const int k = frameRecCount++;
        Rec &r = frameRecs[k];
        r.d        = d;
        r.colored  = colored;
        r.mayWarp  = d.mode != ra::RGBA && shaderType != 0 /* Shader::SPRITE: shader.h comes after this file */ &&
                     (Core::pass == Core::passCompose || Core::pass == Core::passAmbient);
        r.shading  = swShading;
        r.cull     = cullMode;
        r.alphaMat = clamp(active.material.w, 0.0f, 1.0f);
        // viewport x view-projection x model: clip space with x/w, y/w in pixels
        const short4 &vp = swViewport;
        r.m.viewport(float(vp.x), float(Core::height - vp.y), float(vp.z), -float(vp.w), 0.0f, 1.0f);
        r.m = r.m * mViewProj * mModel;
        setupLighting(r.ls);

        int maxIndex = 0;
        for (int i = 0; i < range.iCount; i++) maxIndex = max(maxIndex, int(ib[i]));
        r.iCount = range.iCount;
        r.vCount = maxIndex + 1;
        if (mesh->dynamic) {
            // the game rewrites a dynamic mesh between draws: this draw's part, copied
            grow(frameVerts, frameVertCap, frameVertCount + r.vCount);
            grow(frameIdx, frameIdxCap, frameIdxCount + r.iCount);
            ra::copy(frameVerts + frameVertCount, vb, sizeof(Vertex) * r.vCount);
            ra::copy(frameIdx + frameIdxCount, ib, sizeof(Index) * r.iCount);
            r.vb = NULL;
            r.ib = NULL;
            r.vOff = frameVertCount;
            r.iOff = frameIdxCount;
            frameVertCount += r.vCount;
            frameIdxCount  += r.iCount;
        } else {
            r.vb = vb;
            r.ib = ib;
            r.vOff = r.iOff = 0;
        }
        r.worker = r.first = r.count = 0;

        grow(frameItems, frameItemCap, frameItemCount + 1);
        Item &it = frameItems[frameItemCount++];
        it.rec = k;
        it.color = it.depth = false;
        it.clearColor = 0;
    }

    void initPalette(Color24 *palette, uint8 *lightmap) {
        for (uint32 i = 0; i < 256; i++) {
            const Color24 &p = palette[i];
            swPaletteColor[i] = CONV_COLOR(p.r, p.g, p.b);
            swPaletteWater[i] = CONV_COLOR((uint32(p.r) * 150) >> 8, (uint32(p.g) * 230) >> 8, (uint32(p.b) * 230) >> 8);
            swPaletteGray[i]  = CONV_COLOR((i * 57) >> 8, (i * 29) >> 8, (i * 112) >> 8);
        }
        // the tiles' colours are this palette's from now on
        freeMips();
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
