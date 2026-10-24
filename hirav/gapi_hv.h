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
#include <stddef.h>
#include "core.h"
#include "raster.h"
#include "plat.h"
#include "vmath.h"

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
    bool shaderUnderwater = false;        // and whether it is under water (cache.h, HIRAV)
    bool viewUnderwater = false;          // the camera is (level.h renderView, HIRAV)

    // THE WATER'S EFFECTS (the settings, all on by default): under water, the light
    // shimmers a vertex at a time (`caustics_vertex`: the GL path's VERT_CAUSTICS) and
    // caustics play over the floors a pixel at a time (`caustics_pixel`: its
    // OPT_CAUSTICS, the pattern made, not simulated); the view sways while the camera is
    // under (`wobble`: the original game's); the water's surface ripples (`ripple`)
    int fxCausticsVertex = 1, fxCausticsPixel = 1, fxWobble = 1, fxRipple = 1;
    int fxTest = 0;                       // (`water_test`: every room and the view as if under water)

    // AN ANIMATED TEXTURE FLOWS (`anim_fade`): the game steps it to its next frame every
    // sixth of a second; the faces are drawn with that next frame mixed in by how far to
    // it the clock is (mesh.h and level.h, HIRAV, hand over the frames and the phase)
    int fxFade = 1;

    // THE LIGHT'S CURVE (`lighting.gamma`, a percentage k; off or 0: none, no cost): a vertex's brightness b (1: the texture
    // as it is) made b (1 + k (b - 1)) below 1 -- between b and b^2: the dim dimmer, deeper
    // shadows -- and as it was from 1 up (the brightly lit not blown out). The unlit (the
    // interface, the menus, the videos) as they are.
    float lightGamma = 0.5f;
    float animPhase = 0.0f;
    const ::Vertex *animNextVB = NULL;    // the next draw's next frames (a dynamic mesh's), or none
    inline void animNext(const ::Vertex *v) { animNextVB = fxFade ? v : NULL; }
    uint8   swCaustic[ra::kCausticSize * ra::kCausticSize];
    bool    frameUnderwater = false;      // a draw under water this frame: the caustics made
    // THE VIEW UNDER WATER sways: each row of the picture shifted across by a wave down
    // the screen (ra::Tri::sway), made once a frame when a draw sways
    int16   *swSway = NULL;  int swSwayCap = 0;
    bool    frameSway = false;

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
        plat_doing("making the tiles' mip chains", NULL);
        plat_parallel(prepareTile, &p, count);
        plat_done();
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
        // under water (the caustics): the clock, the water's level (y, down the world)
        // and the model's rows, its space to the world's
        bool  uw;
        float time, waterY;
        float mx[4], my[4], mz[4];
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
        ls.uw     = (shaderUnderwater || fxTest) && Core::pass == Core::passCompose && (shaderType == 2 || shaderType == 3);
        if (fxTest && !shaderUnderwater) Core::params.y = -1e9f;      // (all of it below the water)
        ls.time   = Core::params.x;
        ls.waterY = Core::params.y;
        const mat4 &mm = mModel;
        ls.mx[0] = mm.e00;  ls.mx[1] = mm.e01;  ls.mx[2] = mm.e02;  ls.mx[3] = mm.e03;
        ls.my[0] = mm.e10;  ls.my[1] = mm.e11;  ls.my[2] = mm.e12;  ls.my[3] = mm.e13;
        ls.mz[0] = mm.e20;  ls.mz[1] = mm.e21;  ls.mz[2] = mm.e22;  ls.mz[3] = mm.e23;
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
        if (lightGamma > 0.0f) b *= 1.0f + lightGamma * (min(b, 1.0f) - 1.0f);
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
        bool          soft;               // ra::Tri::soft
        bool          fade;               // the next frame's coordinates are the vertices' (FX_FADE)
        short4        clip;
    };

    // A draw as recorded: what the face-making needs, all of it fixed at the DIP
    struct Rec {
        Draw          d;
        bool          colored, mayWarp, shading;
        bool          flatW;              // w the same for every vertex: no perspective (emit())
        bool          anim;               // `anim_fade`: its next frames in frameNextTC (at vOff), mixed in
        uint8         fadeK;              //   by this much, 0..128
        bool          sway;               // `wobble`: the view is under water: its rows sway (ra::Tri::sway)
        bool          swim;               // ...or this is under water, seen from above: its texture swims
        int           cull;
        float         alphaMat;
        mat4          m;                  // viewport x view-projection x model
        LightSetup    ls;
        const Vertex  *vb;                // the range's vertices (vStart applied) and indices,
        const Index   *ib;                // or NULL: in the frame's copy (dynamic meshes), at
        int           vOff, iOff;         // vOff (its vertex vMin there) and iOff
        int           iCount, vMin, vCount;           // the vertices named: [vMin, vMin + vCount)
        // the preparing step's: its parts of triangles (frameTParts)
        int           tFirst, tCount;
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
    short4 *frameNextTC = NULL; int frameNextCap = 0;                       // their next frames' coordinates, where animated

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
        float wx, wz, cw;         // under water: the world's x and z, the caustics' weight
        float ww;                 // seen from above: how far the texture swims, texels
        float u2, v2;             // an animated texture: its next frame's coordinates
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

    // A PART'S VERTICES: the ones its triangles name, first to last (a window: the
    // game's meshes keep a face's vertices together, ~35 for 128 triangles), each
    // transformed, projected and lit once, into its thread's scratch -- what a CV
    // holds, a value an array (CV's order), small and so always in the cache. (The
    // whole frame's in arrays of their own cost more in cache misses than the work.)
    enum { V_COUNT = int(sizeof(CV) / sizeof(float)), kWindow = 512 };
    enum { CV_X, CV_Y, CV_Z, CV_W, CV_U, CV_V, CV_QU, CV_QV, CV_L, CV_F, CV_R, CV_G, CV_B, CV_A, CV_SX, CV_SY, CV_IW, CV_WX, CV_WZ, CV_CW, CV_WW, CV_U2, CV_V2 };

    inline void cvFrom(CV &o, float *const *a, int i) {
        float *d = &o.x;
        for (int k = 0; k < V_COUNT; k++) d[k] = a[k][i];
    }

    // A drawing thread's own: its faces, its vertices' scratch, its counts
    struct Worker {
        ra::Tri *tris;  int triCount, triCap;
        float   *sv[V_COUNT];             // kWindow each
        int     culled, clipped;
    };
    Worker  *workers = NULL;
    int     workerCount = 0;
    int     prepStop = 0;                 // (the replay: 1 the triangles left out, 2 all but their rejection)

    // A part of the preparing step's work, a thread's at a time: a recorded draw's
    // triangles [from, to), and the list they went to
    struct Part { int rec, from, to, worker, first, count; };
    Part   *frameTParts = NULL;  int frameTPartCount = 0, frameTPartCap = 0;
    static const int kTriPart = 128;

    void workersFor(int n) {
        if (n <= workerCount) return;
        Worker *w = new Worker[n];
        memset(w, 0, sizeof(Worker) * n);
        if (workers) {
            memcpy(w, workers, sizeof(Worker) * workerCount);
            delete[] workers;
        }
        for (int i = workerCount; i < n; i++)
            for (int k = 0; k < V_COUNT; k++) w[i].sv[k] = new float[kWindow];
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
        t.soft  = d.soft;
        t.flat  = swPaletteColor[flat];
        t.tint[0] = d.tint[0];  t.tint[1] = d.tint[1];  t.tint[2] = d.tint[2];
        t.tex   = d.tex;
        t.tw    = d.tw;
        t.th    = d.th;
        const float inv = 1.0f / det;
        plane(t.iw, sx, sy, iw[0], iw[1], iw[2], inv);
        // the depth: 1/w (the far's precision kept: the floats' near 0), or with no
        // perspective (the inventory's items: w the same everywhere, 1/w no depth
        // at all) 1 - z/w, GL's
        if (r.flatW) {
            t.flags |= ra::F_ZDEPTH;
            plane(t.dz, sx, sy, 1.0f - a.z * iw[0], 1.0f - b.z * iw[1], 1.0f - c.z * iw[2], inv);
        }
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
        // the face's own texture in the page (its corners' texel centres)
        t.u0 = min(a.u, min(b.u, c.u));  t.u1 = max(a.u, max(b.u, c.u));
        t.v0 = min(a.v, min(b.v, c.v));  t.v1 = max(a.v, max(b.v, c.v));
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
        // the water's effects: the caustics' place in the world (x/w, z/w: divided by
        // 1/w a pixel) and weight; the ripple on the water's surface
        t.fx = 0;
        t.time = r.ls.time;
        t.caustic = NULL;
        if (r.ls.uw && fxCausticsPixel && d.mode != ra::RGBA) {
            t.fx |= ra::FX_CAUSTICS;
            t.caustic = swCaustic;
            plane(t.cx, sx, sy, a.wx * iw[0], b.wx * iw[1], c.wx * iw[2], inv);
            plane(t.cz, sx, sy, a.wz * iw[0], b.wz * iw[1], c.wz * iw[2], inv);
            plane(t.cw, sx, sy, a.cw, b.cw, c.cw, inv);
        }
        if (d.soft && fxRipple) t.fx |= ra::FX_RIPPLE;
        if (r.swim) {
            t.fx |= ra::FX_SWIM;
            plane(t.ww, sx, sy, a.ww, b.ww, c.ww, inv);
        }
        t.sway = r.sway ? swSway : NULL;
        if (d.fade && d.mode == ra::TILE && r.fadeK) {
            // an animated texture: its next frame's planes (warped as the frame's) and rectangle
            t.fx  |= ra::FX_FADE;
            t.fade = r.fadeK;
            if (d.warp) {
                plane(t.uw2, sx, sy, a.u2 * a.qu * iw[0], b.u2 * b.qu * iw[1], c.u2 * c.qu * iw[2], inv);
                plane(t.vw2, sx, sy, a.v2 * a.qv * iw[0], b.v2 * b.qv * iw[1], c.v2 * c.qv * iw[2], inv);
            } else {
                plane(t.uw2, sx, sy, a.u2 * iw[0], b.u2 * iw[1], c.u2 * iw[2], inv);
                plane(t.vw2, sx, sy, a.v2 * iw[0], b.v2 * iw[1], c.v2 * iw[2], inv);
            }
            t.u0b = min(a.u2, min(b.u2, c.u2));  t.u1b = max(a.u2, max(b.u2, c.u2));
            t.v0b = min(a.v2, min(b.v2, c.v2));  t.v1b = max(a.v2, max(b.v2, c.v2));
        }
    }

    // A vertex, by the scalar code (the vector unit's, vertexBlock(), does the same)
    void vertexOne(const Rec &r, const Vertex &v, float *const *out, int at) {
        const Draw &d = r.d;
        CV o;
        o.wx = o.wz = o.cw = o.ww = 0.0f;    // (the water's effects: the vector unit's alone)
        const vec4 c = r.m * vec4(float(v.coord.x), float(v.coord.y), float(v.coord.z), 1.0f);
        o.x = c.x;  o.y = c.y;  o.z = c.z;  o.w = c.w;
        project(o);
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
                shade(r.ls, v, d.mode == ra::FLAT || v.color.w == 142 || (v.color.x == 255 && v.color.y == 255 && v.color.z == 255), o.l, o.f);
            else {
                o.l = 128.0f;                       // unshaded: the palette as it is
                o.f = 1.0f;
            }
            o.r = o.g = o.b = 255.0f;
            o.a = float(v.light.w) * r.alphaMat;
        }
        o.u2 = o.u;  o.v2 = o.v;             // (and the crossfade)
        const float *s = &o.x;
        for (int k = 0; k < V_COUNT; k++) out[k][at] = s[k];
    }

#if defined(__riscv_vector)
    typedef vfloat32m2_t VF;
    typedef vuint32m2_t  VU;
    typedef vbool16_t    VM;
    inline VF vsplat(float f, size_t vl) { return __riscv_vfmv_v_f_f32m2(f, vl); }
    // 1/x and 1/sqrt(x): the 7-bit estimates and two Newton steps each, ~21 bits
    inline VF vrcp(VF x, size_t vl) {
        VF w = __riscv_vfrec7_v_f32m2(x, vl);
        for (int i = 0; i < 2; i++) w = __riscv_vfmul_vv_f32m2(w, __riscv_vfnmsac_vv_f32m2(vsplat(2.0f, vl), x, w, vl), vl);
        return w;
    }
    inline VF vrsqrt(VF x, size_t vl) {
        VF y = __riscv_vfrsqrt7_v_f32m2(x, vl);
        const VF hx = __riscv_vfmul_vf_f32m2(x, 0.5f, vl);
        for (int i = 0; i < 2; i++)
            y = __riscv_vfmul_vv_f32m2(y, __riscv_vfnmsac_vv_f32m2(vsplat(1.5f, vl), hx, __riscv_vfmul_vv_f32m2(y, y, vl), vl), vl);
        return y;
    }
    // fastExp(), in lanes
    inline VF vfastExp(VF x, size_t vl) {
        const VF t = __riscv_vfmul_vf_f32m2(x, 1.44269504f, vl);
        const vint32m2_t i = __riscv_vfcvt_x_f_v_i32m2_rm(t, __RISCV_FRM_RDN, vl);
        const VF f = __riscv_vfsub_vv_f32m2(t, __riscv_vfcvt_f_x_v_f32m2(i, vl), vl);
        VF p = __riscv_vfmadd_vf_f32m2(f, 0.0781446f, vsplat(0.2261198f, vl), vl);
        p = __riscv_vfmadd_vv_f32m2(p, f, vsplat(0.6951786f, vl), vl);
        p = __riscv_vfmadd_vv_f32m2(p, f, vsplat(1.0f, vl), vl);
        const VF e = __riscv_vreinterpret_v_i32m2_f32m2(__riscv_vsll_vx_i32m2(__riscv_vadd_vx_i32m2(i, 127, vl), 23, vl));
        return __riscv_vfmerge_vfm_f32m2(__riscv_vfmul_vv_f32m2(p, e, vl), 0.0f, __riscv_vmflt_vf_f32m2_b16(x, -80.0f, vl), vl);
    }
    inline VF vclamp(VF x, float lo, float hi, size_t vl) {
        return __riscv_vfmin_vf_f32m2(__riscv_vfmax_vf_f32m2(x, lo, vl), hi, vl);
    }

    // n vertices of a recorded draw, from vb, into out[][0, n), 32 at a time:
    // vertexOne() in lanes (shade() too), the vertices' fields read with strided loads
    void vertexBlock(const Rec &r, const Vertex *vb, int n, float *const *out, const short4 *tc) {
        const Draw &d = r.d;
        const LightSetup &ls = r.ls;
        const mat4 &m = r.m;
        const bool rgba = d.mode == ra::RGBA, flash = rgba && ls.type == 1, shaded = !rgba && r.shading;
        const float tus = float(d.tw) * (1.0f / 32767.0f), tvs = float(d.th) * (1.0f / 32767.0f);
        float *const *o = out;
        const char *src = reinterpret_cast<const char*>(vb);
        const ptrdiff_t st = ptrdiff_t(sizeof(Vertex));
        // each 32 vertices first copied whole, loads in a row (the vector unit's
        // strided loads take their cache misses one element at a time: from memory
        // the vertices cost ~4x what they do from the cache)
        Vertex here[32];
        for (int i = 0; i < n;) {
            const size_t vl = __riscv_vsetvl_e32m2(size_t(n - i));
            ra::copy(here, src + size_t(i) * sizeof(Vertex), vl * sizeof(Vertex));
            const char *q = reinterpret_cast<const char*>(here);
            auto s16 = [&](size_t off) {
                return __riscv_vfwcvt_f_x_v_f32m2(__riscv_vlse16_v_i16m1(reinterpret_cast<const int16_t*>(q + off), st, vl), vl);
            };
            auto word = [&](size_t off) { return __riscv_vlse32_v_u32m2(reinterpret_cast<const uint32_t*>(q + off), st, vl); };
            auto byte = [&](VU w, int k) {
                return __riscv_vfcvt_f_xu_v_f32m2(__riscv_vand_vx_u32m2(__riscv_vsrl_vx_u32m2(w, size_t(8 * k), vl), 0xFF, vl), vl);
            };
            auto put = [&](int k, VF v) { __riscv_vse32_v_f32m2(o[k] + i, v, vl); };
            // the position: m x (p, 1); on the screen, and 1/w, where w > 0
            const size_t pc = offsetof(Vertex, coord), pn = offsetof(Vertex, normal), pt = offsetof(Vertex, texCoord);
            const VF px = s16(pc), py = s16(pc + 2), pz = s16(pc + 4);
            auto row = [&](float a, float b, float c, float e) {
                return __riscv_vfmacc_vf_f32m2(__riscv_vfmacc_vf_f32m2(__riscv_vfmacc_vf_f32m2(vsplat(e, vl), a, px, vl), b, py, vl), c, pz, vl);
            };
            const VF cx = row(m.e00, m.e01, m.e02, m.e03), cy = row(m.e10, m.e11, m.e12, m.e13);
            const VF cz = row(m.e20, m.e21, m.e22, m.e23), cw = row(m.e30, m.e31, m.e32, m.e33);
            const VF iw = __riscv_vfmerge_vfm_f32m2(vrcp(cw, vl), 0.0f, __riscv_vmfle_vf_f32m2_b16(cw, 0.0f, vl), vl);
            // under water: the place in the world (the caustics), and whether below the
            // water's level (a model half out of it)
            VF wx = px, wy = py, wz = pz;
            VM below = __riscv_vmset_m_b16(vl);
            if (ls.uw) {
                auto wrow = [&](const float *e) {
                    return __riscv_vfmacc_vf_f32m2(__riscv_vfmacc_vf_f32m2(__riscv_vfmacc_vf_f32m2(vsplat(e[3], vl), e[0], px, vl), e[1], py, vl), e[2], pz, vl);
                };
                wx = wrow(ls.mx);  wy = wrow(ls.my);  wz = wrow(ls.mz);
                if (ls.type == 3) below = __riscv_vmfge_vf_f32m2_b16(wy, ls.waterY, vl);
                put(CV_WX, wx);  put(CV_WZ, wz);  put(CV_CW, vsplat(0.0f, vl));
            }
            put(CV_X, cx);  put(CV_Y, cy);  put(CV_Z, cz);  put(CV_W, cw);
            put(CV_IW, iw);
            put(CV_SX, __riscv_vfmul_vv_f32m2(cx, iw, vl));
            put(CV_SY, __riscv_vfmul_vv_f32m2(cy, iw, vl));
            // seen from above, what is under water swims: its texture as far as its depth
            // below the surface says (none at it: no seam at the waterline), 1.125 texels
            // 256 units down and below
            if (r.swim)
                put(CV_WW, __riscv_vfmul_vf_f32m2(vclamp(__riscv_vfmul_vf_f32m2(__riscv_vfsub_vf_f32m2(wy, ls.waterY, vl), 1.0f / 256.0f, vl), 0.0f, 1.0f, vl), 1.125f, vl));
            // the texture coordinates and their warp
            const VF tx = s16(pt), ty = s16(pt + 2), tz = s16(pt + 4), tw = s16(pt + 6);
            put(CV_U, rgba ? __riscv_vfmul_vf_f32m2(tx, tus, vl) : __riscv_vfadd_vf_f32m2(tx, 0.5f, vl));
            put(CV_V, rgba ? __riscv_vfmul_vf_f32m2(ty, tvs, vl) : __riscv_vfadd_vf_f32m2(ty, 0.5f, vl));
            put(CV_QU, __riscv_vfmerge_vfm_f32m2(__riscv_vfmul_vf_f32m2(tz, 1.0f / 32767.0f, vl), 1.0f, __riscv_vmfle_vf_f32m2_b16(tz, 0.0f, vl), vl));
            put(CV_QV, __riscv_vfmerge_vfm_f32m2(__riscv_vfmul_vf_f32m2(tw, 1.0f / 32767.0f, vl), 1.0f, __riscv_vmfle_vf_f32m2_b16(tw, 0.0f, vl), vl));
            if (tc) {
                // the next frame's coordinates (an animated texture), as the frame's
                const int16_t *t16 = reinterpret_cast<const int16_t*>(tc + i);
                put(CV_U2, __riscv_vfadd_vf_f32m2(__riscv_vfwcvt_f_x_v_f32m2(__riscv_vlse16_v_i16m1(t16, 8, vl), vl), 0.5f, vl));
                put(CV_V2, __riscv_vfadd_vf_f32m2(__riscv_vfwcvt_f_x_v_f32m2(__riscv_vlse16_v_i16m1(t16 + 1, 8, vl), vl), 0.5f, vl));
            }
            // the light and the colour
            const VU col = word(offsetof(Vertex, color)), lit = word(offsetof(Vertex, light));
            VF l = vsplat(128.0f, vl), f = vsplat(1.0f, vl);
            if (flash) {
                const float k = ls.matX * 2.0f * (1.0f / 255.0f), add = ls.matW;
                auto ch = [&](int c) { return __riscv_vfmul_vf_f32m2(vclamp(__riscv_vfmadd_vf_f32m2(byte(col, c), k, vsplat(add, vl), vl), 0.0f, 1.0f, vl), 255.0f, vl); };
                put(CV_R, ch(0));  put(CV_G, ch(1));  put(CV_B, ch(2));  put(CV_A, vsplat(255.0f, vl));
            } else if (rgba) {
                put(CV_R, byte(lit, 0));  put(CV_G, byte(lit, 1));  put(CV_B, byte(lit, 2));
                put(CV_A, __riscv_vfmul_vf_f32m2(byte(lit, 3), r.alphaMat, vl));
            } else {
                if (shaded) {
                    // shade(): the normal made unit; the diffuse; the light by the kind
                    VF nx = s16(pn), ny = s16(pn + 2), nz = s16(pn + 4);
                    const VF nl2 = __riscv_vfmacc_vv_f32m2(__riscv_vfmacc_vv_f32m2(__riscv_vfmul_vv_f32m2(nx, nx, vl), ny, ny, vl), nz, nz, vl);
                    const VF ni = __riscv_vfmerge_vfm_f32m2(vrsqrt(nl2, vl), 0.0f, __riscv_vmfle_vf_f32m2_b16(nl2, 0.0f, vl), vl);
                    nx = __riscv_vfmul_vv_f32m2(nx, ni, vl);  ny = __riscv_vfmul_vv_f32m2(ny, ni, vl);  nz = __riscv_vfmul_vv_f32m2(nz, ni, vl);
                    VF dif = __riscv_vfmul_vf_f32m2(__riscv_vfadd_vv_f32m2(__riscv_vfadd_vv_f32m2(byte(col, 0), byte(col, 1), vl), byte(col, 2), vl), 1.0f / 765.0f, vl);
                    if (d.mode == ra::FLAT) dif = vsplat(1.0f, vl);
                    else {
                        // white: a flat face's vertex (colour.w 142), or a colour of 255, 255, 255
                        dif = __riscv_vfmerge_vfm_f32m2(dif, 1.0f, __riscv_vmseq_vx_u32m2_b16(__riscv_vand_vx_u32m2(col, 0x00FFFFFFu, vl), 0x00FFFFFFu, vl), vl);
                        dif = __riscv_vfmerge_vfm_f32m2(dif, 1.0f, __riscv_vmseq_vx_u32m2_b16(__riscv_vsrl_vx_u32m2(col, 24, vl), 142, vl), vl);
                    }
                    dif = __riscv_vfmul_vf_f32m2(dif, ls.matX * 2.0f, vl);
                    const VF vlight = __riscv_vfmul_vf_f32m2(__riscv_vfadd_vv_f32m2(__riscv_vfadd_vv_f32m2(byte(lit, 0), byte(lit, 1), vl), byte(lit, 2), vl), 1.0f / 765.0f, vl);
                    // a light: its intensity x max(0, n.l) x max(0, 1 - |l|^2), l = (pos - p) x radius
                    auto term = [&](VF L, int li, VF ex, VF ey, VF ez) {
                        if (ls.intensity[li] <= 0.0f) return L;
                        const VF lx = __riscv_vfmul_vf_f32m2(__riscv_vfrsub_vf_f32m2(px, ls.pos[li].x, vl), ls.radius[li], vl);
                        const VF ly = __riscv_vfmul_vf_f32m2(__riscv_vfrsub_vf_f32m2(py, ls.pos[li].y, vl), ls.radius[li], vl);
                        const VF lz = __riscv_vfmul_vf_f32m2(__riscv_vfrsub_vf_f32m2(pz, ls.pos[li].z, vl), ls.radius[li], vl);
                        const VF att = __riscv_vfmacc_vv_f32m2(__riscv_vfmacc_vv_f32m2(__riscv_vfmul_vv_f32m2(lx, lx, vl), ly, ly, vl), lz, lz, vl);
                        const VF lum = __riscv_vfmul_vv_f32m2(__riscv_vfmacc_vv_f32m2(__riscv_vfmacc_vv_f32m2(
                            __riscv_vfmul_vv_f32m2(ex, lx, vl), ey, ly, vl), ez, lz, vl), vrsqrt(att, vl), vl);
                        const VM ok = __riscv_vmand_mm_b16(__riscv_vmand_mm_b16(__riscv_vmflt_vf_f32m2_b16(att, 1.0f, vl),
                            __riscv_vmfgt_vf_f32m2_b16(att, 0.0f, vl), vl), __riscv_vmfgt_vf_f32m2_b16(lum, 0.0f, vl), vl);
                        const VF t = __riscv_vfmul_vf_f32m2(__riscv_vfmul_vv_f32m2(lum, __riscv_vfrsub_vf_f32m2(att, 1.0f, vl), vl), ls.intensity[li], vl);
                        return __riscv_vfadd_vv_f32m2_mu(ok, L, L, t, vl);
                    };
                    // under water: the light shimmers (the GL path's VERT_CAUSTICS: a model's
                    // ambient, a room's own light, x 0.5 + 0.75 |sin(world . (1, 1, 1) / 1024 + t)|),
                    // and an upward face takes the caustics (their weight: light units a byte)
                    VF shimmer = vsplat(1.0f, vl);
                    if (ls.uw) {
                        if (fxCausticsVertex) {
                            const VF ph = __riscv_vfmadd_vf_f32m2(__riscv_vfadd_vv_f32m2(__riscv_vfadd_vv_f32m2(wx, wy, vl), wz, vl),
                                                                  1.0f / 1024.0f, vsplat(ls.time * 1.6f, vl), vl);
                            shimmer = __riscv_vfmadd_vf_f32m2(__riscv_vfabs_v_f32m2(hv::vsin(ph, vl), vl), 0.75f, vsplat(0.5f, vl), vl);
                            shimmer = __riscv_vfmerge_vfm_f32m2(shimmer, 1.0f, __riscv_vmnot_m_b16(below, vl), vl);
                        }
                        if (fxCausticsPixel) {
                            const VF nyw = __riscv_vfmacc_vf_f32m2(__riscv_vfmacc_vf_f32m2(__riscv_vfmul_vf_f32m2(nx, ls.my[0], vl), ls.my[1], ny, vl), ls.my[2], nz, vl);
                            const VF kw = __riscv_vfmul_vf_f32m2(__riscv_vfmax_vf_f32m2(__riscv_vfneg_v_f32m2(nyw, vl), 0.0f, vl), 0.41f, vl);
                            put(CV_CW, __riscv_vfmerge_vfm_f32m2(kw, 0.0f, __riscv_vmnot_m_b16(below, vl), vl));
                        }
                    }
                    VF L;
                    switch (ls.type) {
                        case 3 :                      // Shader::ENTITY
                            L = __riscv_vfmul_vf_f32m2(shimmer, ls.matY, vl);
                            for (int li = 0; li < MAX_LIGHTS; li++) L = term(L, li, nx, ny, nz);
                            break;
                        case 2 :                      // Shader::ROOM
                            L = __riscv_vfmul_vv_f32m2(vlight, shimmer, vl);
                            for (int li = 1; li < MAX_LIGHTS; li++) L = term(L, li, nx, ny, nz);
                            break;
                        case 0 : {                    // Shader::SPRITE: lit toward the eye
                            VF ex = __riscv_vfrsub_vf_f32m2(px, ls.view.x, vl), ey = __riscv_vfrsub_vf_f32m2(py, ls.view.y, vl);
                            VF ez = __riscv_vfrsub_vf_f32m2(pz, ls.view.z, vl);
                            const VF e2 = __riscv_vfmacc_vv_f32m2(__riscv_vfmacc_vv_f32m2(__riscv_vfmul_vv_f32m2(ex, ex, vl), ey, ey, vl), ez, ez, vl);
                            const VF ei = __riscv_vfmerge_vfm_f32m2(vrsqrt(e2, vl), 0.0f, __riscv_vmfle_vf_f32m2_b16(e2, 0.0f, vl), vl);
                            ex = __riscv_vfmul_vv_f32m2(ex, ei, vl);  ey = __riscv_vfmul_vv_f32m2(ey, ei, vl);  ez = __riscv_vfmul_vv_f32m2(ez, ei, vl);
                            L = __riscv_vfmul_vf_f32m2(vlight, ls.matY, vl);
                            for (int li = 1; li < MAX_LIGHTS; li++) L = term(L, li, ex, ey, ez);
                            break;
                        }
                        case 1 :                      // Shader::FLASH: unlit
                            dif = __riscv_vfadd_vf_f32m2(dif, ls.matW, vl);
                            L = vsplat(1.0f, vl);
                            break;
                        default :
                            L = vsplat(1.0f, vl);
                    }
                    VF b = __riscv_vfmul_vv_f32m2(dif, L, vl);
                    if (lightGamma > 0.0f)
                        b = __riscv_vfmul_vv_f32m2(b, __riscv_vfmadd_vf_f32m2(__riscv_vfsub_vf_f32m2(__riscv_vfmin_vf_f32m2(b, 1.0f, vl), 1.0f, vl),
                                                                              lightGamma, vsplat(1.0f, vl), vl), vl);
                    if (ls.fogDensity > 0.0f) {
                        const VF ex = __riscv_vfrsub_vf_f32m2(px, ls.view.x, vl), ey = __riscv_vfrsub_vf_f32m2(py, ls.view.y, vl);
                        const VF ez = __riscv_vfrsub_vf_f32m2(pz, ls.view.z, vl);
                        const VF dist = __riscv_vfsqrt_v_f32m2(__riscv_vfmacc_vv_f32m2(__riscv_vfmacc_vv_f32m2(__riscv_vfmul_vv_f32m2(ex, ex, vl), ey, ey, vl), ez, ez, vl), vl);
                        f = vfastExp(__riscv_vfmul_vf_f32m2(dist, -ls.fogDensity, vl), vl);
                        if (ls.fogBlack) { b = __riscv_vfmul_vv_f32m2(b, f, vl); f = vsplat(1.0f, vl); }
                    }
                    l = vclamp(__riscv_vfmul_vf_f32m2(b, 128.0f, vl), 0.0f, 255.0f, vl);
                }
                put(CV_R, vsplat(255.0f, vl));  put(CV_G, vsplat(255.0f, vl));  put(CV_B, vsplat(255.0f, vl));
                put(CV_A, __riscv_vfmul_vf_f32m2(byte(lit, 3), r.alphaMat, vl));
            }
            put(CV_L, l);
            put(CV_F, f);
            i += int(vl);
        }
    }
#else
    void vertexBlock(const Rec &r, const Vertex *vb, int n, float *const *out, const short4 *tc) {
        (void)tc;
        for (int i = 0; i < n; i++) vertexOne(r, vb[i], out, i);
    }
#endif

    // Triangles [from, to) of a recorded draw made into faces, in thread `wk`'s list,
    // their vertices those named lo .. hi (fewer than kWindow)
    void triangles(Worker &wk, const Rec &r, const Vertex *vb, const Index *ib, int from, int to, int lo, int hi, const short4 *tc) {
        const Draw   &d  = r.d;
        const short4 clip = d.clip;
        const float cx0 = clip.x, cx1 = clip.z, cy0 = clip.y, cy1 = clip.w;
        // the vertices, into the scratch: vertex `index` at [index - lo]
        float *const *A = wk.sv;
        vertexBlock(r, vb + lo, hi - lo + 1, A, tc ? tc + lo : NULL);
        if (prepStop == 1) return;
        const int base = -lo;

        // FIRST THE POSITIONS: behind the eye, past one edge of the scissor, or (in
        // front of the near plane) facing away -- nothing to draw. The vector unit
        // tests 32 triangles at a time (the vertices' values gathered); the numbers
        // of the rest go to `keep`.
        int keep[kTriPart], kept = 0;
#if defined(__riscv_vector)
        {
            const float *SX = A[CV_SX] + base, *SY = A[CV_SY] + base, *Z = A[CV_Z] + base, *W = A[CV_W] + base;
            Index tri[3 * 32];
            for (int t = from; t < to;) {
                const size_t vl = __riscv_vsetvl_e32m2(size_t(to - t));
                ra::copy(tri, ib + 3 * t, vl * 3 * sizeof(Index));     // (as the vertices: loads in a row first)
                auto idx = [&](int k) {
                    return __riscv_vsll_vx_u32m2(__riscv_vwcvtu_x_x_v_u32m2(__riscv_vlse16_v_u16m1(tri + k, 6, vl), vl), 2, vl);
                };
                const VU oa = idx(0), ob = idx(1), oc = idx(2);
                auto g = [&](const float *a, VU o) { return __riscv_vluxei32_v_f32m2(a, o, vl); };
                const VF za = g(Z, oa), zb = g(Z, ob), zc = g(Z, oc), wa = g(W, oa), wb = g(W, ob), wc = g(W, oc);
                const VF xa = g(SX, oa), xb = g(SX, ob), xc = g(SX, oc), ya = g(SY, oa), yb = g(SY, ob), yc = g(SY, oc);
                auto all3 = [&](VM a, VM b, VM c) { return __riscv_vmand_mm_b16(__riscv_vmand_mm_b16(a, b, vl), c, vl); };
                const VM behind = all3(__riscv_vmflt_vf_f32m2_b16(za, 0.0f, vl), __riscv_vmflt_vf_f32m2_b16(zb, 0.0f, vl), __riscv_vmflt_vf_f32m2_b16(zc, 0.0f, vl));
                const VM allPos = all3(__riscv_vmfgt_vf_f32m2_b16(wa, 0.0f, vl), __riscv_vmfgt_vf_f32m2_b16(wb, 0.0f, vl), __riscv_vmfgt_vf_f32m2_b16(wc, 0.0f, vl));
                VM off = all3(__riscv_vmflt_vf_f32m2_b16(xa, cx0, vl), __riscv_vmflt_vf_f32m2_b16(xb, cx0, vl), __riscv_vmflt_vf_f32m2_b16(xc, cx0, vl));
                off = __riscv_vmor_mm_b16(off, all3(__riscv_vmfgt_vf_f32m2_b16(xa, cx1, vl), __riscv_vmfgt_vf_f32m2_b16(xb, cx1, vl), __riscv_vmfgt_vf_f32m2_b16(xc, cx1, vl)), vl);
                off = __riscv_vmor_mm_b16(off, all3(__riscv_vmflt_vf_f32m2_b16(ya, cy0, vl), __riscv_vmflt_vf_f32m2_b16(yb, cy0, vl), __riscv_vmflt_vf_f32m2_b16(yc, cy0, vl)), vl);
                off = __riscv_vmor_mm_b16(off, all3(__riscv_vmfgt_vf_f32m2_b16(ya, cy1, vl), __riscv_vmfgt_vf_f32m2_b16(yb, cy1, vl), __riscv_vmfgt_vf_f32m2_b16(yc, cy1, vl)), vl);
                off = __riscv_vmandn_mm_b16(__riscv_vmand_mm_b16(off, allPos, vl), behind, vl);
                const VM front = __riscv_vmand_mm_b16(allPos, all3(__riscv_vmfge_vf_f32m2_b16(za, 0.0f, vl), __riscv_vmfge_vf_f32m2_b16(zb, 0.0f, vl), __riscv_vmfge_vf_f32m2_b16(zc, 0.0f, vl)), vl);
                const VF area = __riscv_vfsub_vv_f32m2(__riscv_vfmul_vv_f32m2(__riscv_vfsub_vv_f32m2(xb, xa, vl), __riscv_vfsub_vv_f32m2(yc, ya, vl), vl),
                                                       __riscv_vfmul_vv_f32m2(__riscv_vfsub_vv_f32m2(xc, xa, vl), __riscv_vfsub_vv_f32m2(yb, ya, vl), vl), vl);
                VM away = r.cull == RS_CULL_FRONT ? __riscv_vmflt_vf_f32m2_b16(area, 0.0f, vl) :
                          r.cull == RS_CULL_BACK  ? __riscv_vmfgt_vf_f32m2_b16(area, 0.0f, vl) : __riscv_vmclr_m_b16(vl);
                away = __riscv_vmandn_mm_b16(__riscv_vmandn_mm_b16(__riscv_vmand_mm_b16(away, front, vl), off, vl), behind, vl);
                const VM gone = __riscv_vmor_mm_b16(__riscv_vmor_mm_b16(behind, off, vl), away, vl);
                const VM kept_m = __riscv_vmnot_m_b16(gone, vl);
                const VU num = __riscv_vadd_vx_u32m2(__riscv_vid_v_u32m2(vl), uint32_t(t), vl);
                __riscv_vse32_v_u32m2(reinterpret_cast<uint32_t*>(keep + kept), __riscv_vcompress_vm_u32m2(num, kept_m, vl), __riscv_vcpop_m_b16(kept_m, vl));
                kept += int(__riscv_vcpop_m_b16(kept_m, vl));
                wk.clipped += int(__riscv_vcpop_m_b16(off, vl));
                wk.culled  += int(__riscv_vcpop_m_b16(away, vl));
                t += int(vl);
            }
        }
#else
        for (int t = from; t < to; t++) {
            CV a, b, c;
            cvFrom(a, A, base + ib[3 * t]);  cvFrom(b, A, base + ib[3 * t + 1]);  cvFrom(c, A, base + ib[3 * t + 2]);
            if (a.z < 0.0f && b.z < 0.0f && c.z < 0.0f) continue;
            if (a.w > 0.0f && b.w > 0.0f && c.w > 0.0f) {
                if ((a.sx < cx0 && b.sx < cx0 && c.sx < cx0) || (a.sx > cx1 && b.sx > cx1 && c.sx > cx1) ||
                    (a.sy < cy0 && b.sy < cy0 && c.sy < cy0) || (a.sy > cy1 && b.sy > cy1 && c.sy > cy1)) {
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
            keep[kept++] = t;
        }
#endif
        if (prepStop == 2) return;

        // THE REST, one at a time: clipped against the near plane (and a guard band
        // only when needed), and set up
        for (int k = 0; k < kept; k++) {
            const int i = keep[k] * 3;
            CV poly[2][12];
            int n = 3;
            cvFrom(poly[0][0], A, base + ib[i]);  cvFrom(poly[0][1], A, base + ib[i + 1]);  cvFrom(poly[0][2], A, base + ib[i + 2]);
            const CV &a = poly[0][0], &b = poly[0][1], &c = poly[0][2];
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
            for (int q = 0; q < n && !far; q++) {
                const CV &p = poly[cur][q];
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
                for (int q = 0; q < n; q++) {
                    const CV &s = p[q], &t = p[(q + 1) % n];
                    area += s.sx * t.sy - t.sx * s.sy;
                }
                if ((r.cull == RS_CULL_FRONT && area < 0.0f) || (r.cull == RS_CULL_BACK && area > 0.0f)) {
                    wk.culled++;
                    continue;
                }
            }

            // a warped face: its q differ (a trapezoid's); else the plain perspective path
            Draw dd = d;
            dd.fade = tc != NULL;
            const bool flatFace = d.mode == ra::FLAT || (r.colored && vb[ib[i]].color.w == 142);
            if (flatFace) dd.mode = ra::FLAT;
            dd.warp = !flatFace && r.mayWarp && (fabsf(p[0].qu - 1.0f) > 1e-3f || fabsf(p[0].qv - 1.0f) > 1e-3f ||
                                    fabsf(p[1].qu - p[0].qu) > 1e-3f || fabsf(p[1].qv - p[0].qv) > 1e-3f ||
                                    fabsf(p[2].qu - p[0].qu) > 1e-3f || fabsf(p[2].qv - p[0].qv) > 1e-3f);
            const uint8 flat = flatFace ? vb[ib[i]].color.x : 0;
            // a room's blended face lying flat -- the water's surface -- fades at its
            // texture's edges; a standing one (leaves, grates) keeps them sharp
            if (!flatFace && d.mode == ra::TILE && (d.blend == ra::B_PREMULT || d.blend == ra::B_ALPHA) && r.ls.type == 2) {
                const short4 &p0 = vb[ib[i]].coord, &p1 = vb[ib[i + 1]].coord, &p2 = vb[ib[i + 2]].coord;
                const vec3 e1 = vec3(float(p1.x - p0.x), float(p1.y - p0.y), float(p1.z - p0.z));
                const vec3 e2 = vec3(float(p2.x - p0.x), float(p2.y - p0.y), float(p2.z - p0.z));
                const vec3 nn = e1.cross(e2);
                dd.soft = nn.y * nn.y > 0.8f * nn.length2();
            }
            if (prepStop == 3) continue;
            for (int q = 1; q + 1 < n; q++)
                emit(wk, r, dd, p[0], p[q], p[q + 1], flat);
        }
    }

    // A part: its window of vertices, and triangles(); a window too wide for the
    // scratch (vertices far apart), the part halved until it fits -- one triangle
    // still too wide, its three vertices copied
    void trianglePart(Worker &wk, const Rec &r, int from, int to) {
        const Vertex *vb = r.vb ? r.vb : frameVerts + r.vOff - r.vMin;     // vb[index], as named
        const Index  *ib = r.ib ? r.ib : frameIdx + r.iOff;
        int lo = 65535, hi = 0;
        for (int i = 3 * from; i < 3 * to; i++) {
            lo = min(lo, int(ib[i]));
            hi = max(hi, int(ib[i]));
        }
        // an animated draw's next frames, beside its vertices
        const short4 *tc = r.anim ? frameNextTC + r.vOff - r.vMin : NULL;
        if (hi - lo < kWindow) { triangles(wk, r, vb, ib, from, to, lo, hi, tc); return; }
        if (to - from > 1) {
            const int mid = (from + to) / 2;
            trianglePart(wk, r, from, mid);
            trianglePart(wk, r, mid, to);
            return;
        }
        const Vertex v3[3] = { vb[ib[3 * from]], vb[ib[3 * from + 1]], vb[ib[3 * from + 2]] };
        static const Index i3[3] = { 0, 1, 2 };
        triangles(wk, r, v3, i3, 0, 1, 0, 2, NULL);
    }

// ---- the frame: drawn ---------------------------------------------------------------
    ra::Cmd *frameCmds = NULL;  int frameCmdCount = 0, frameCmdCap = 0;
    // THE BINS: each band's commands (their indices, in order), band b's from
    // frameBinStart[b] to frameBinStart[b + 1]
    int     *frameBin  = NULL;  int frameBinCap = 0;
    int     *frameBinStart = NULL;  int frameBinStartCap = 0;

    // The steps' shared state: the frame to draw
    struct Flush {
        ra::Frame    frame;
        int          bands;
    };

    // THE PREPARING STEP, in parts any thread takes
    void trianglePass(void *ctx, int part, int worker) {
        (void)ctx;
        Part &p = frameTParts[part];
        Worker &wk = workers[worker];
        p.worker = worker;
        p.first  = wk.triCount;
        trianglePart(wk, frameRecs[p.rec], p.from, p.to);
        p.count  = wk.triCount - p.first;
    }

    // The parts: each draw's triangles kTriPart at a time
    void makeParts() {
        frameTPartCount = 0;
        for (int k = 0; k < frameRecCount; k++) {
            Rec &r = frameRecs[k];
            r.tFirst = frameTPartCount;
            const int tris = r.iCount / 3;
            for (int i = 0; i < tris; i += kTriPart) {
                grow(frameTParts, frameTPartCap, frameTPartCount + 1);
                Part &p = frameTParts[frameTPartCount++];
                p.rec = k;  p.from = i;  p.to = min(tris, i + kTriPart);
                p.worker = p.first = p.count = 0;
            }
            r.tCount = frameTPartCount - r.tFirst;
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
        grow(swSway, swSwayCap, Core::height + 1);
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
        // last (it may move the first thread's list of triangles, which the frame's
        // commands point into): the preparing, on this thread, whole and its first steps alone
        static const char *steps[4] = { "whole", "the vertices alone", "the vertices and the triangles' rejection", "all but the set-up" };
        for (int stop = 0; stop < 4; stop++) {
            prepStop = stop;
            const int reps = 10;
            const uint64 t0 = plat_time_us();
            for (int r = 0; r < reps; r++) {
                Worker &wk = workers[0];
                const int keep = wk.triCount;
                for (int k = 0; k < frameTPartCount; k++) {
                    const Part &p = frameTParts[k];
                    trianglePart(wk, frameRecs[p.rec], p.from, p.to);
                }
                wk.triCount = keep;
            }
            const uint64 us = (plat_time_us() - t0) / reps;
            snprintf(line, sizeof(line), "gapi: replay, preparing on one thread, %s: %d us", steps[stop], int(us));
            plat_log(line);
        }
        prepStop = 0;
        workers[0].culled = workers[0].clipped = 0;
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

        // PREPARED: the vertices, then the triangles, every thread taking parts until
        // none is left
        Flush fl;
        plat_doing("preparing", NULL);
        // the caustics for this frame, when anything is under water
        if (frameUnderwater && fxCausticsPixel) ra::make_caustics(swCaustic, Core::params.x * 1.6f);
        if (frameSway) {
            const float A = 1.97f * float(Core::width) / 640.0f, t = Core::params.x;
            for (int y = 0; y < Core::height; y++) {
                const float v = A * sinf(float(y) * 0.035f + t * 3.3f);
                swSway[y] = int16(v < 0.0f ? -int(-v + 0.5f) : int(v + 0.5f));
            }
        }
        frameSway = false;
        frameUnderwater = false;
        makeParts();
        plat_parallel(trianglePass, NULL, frameTPartCount);
        const uint64 t1 = plat_time_us();
        plat_done();

        // the commands, stitched back in the game's order
        int tris = 0;
        for (int i = 0; i < frameTPartCount; i++) tris += frameTParts[i].count;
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
            for (int pi = r.tFirst; pi < r.tFirst + r.tCount; pi++) {
                const Part &p = frameTParts[pi];
                const ra::Tri *t = workers[p.worker].tris + p.first;
                for (int k = 0; k < p.count; k++) {
                    ra::Cmd &c = frameCmds[frameCmdCount++];
                    c.kind = ra::C_TRI;
                    c.clear_color = c.clear_depth = 0;
                    c.color = 0;
                    c.tri = t + k;
                }
            }
        }

        // DRAWN: bands of 8 rows, many more than threads, so a band of sky does not
        // leave one idle; each with its own commands
        plat_doing("drawing the bands", NULL);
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
        plat_done();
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
    // 0.75, 0.75, 1.0) -- so the ring floats over the game, not over black. Each
    // step a row at a time on every drawing thread, the vector unit's (the inventory
    // opened at once: ~10 ms on one thread, scalar).
    struct Background {
        const ColorSW *src;  int pitch, sw, sh;
        float *lum, *tmp;  uint32 *out;  int W, H;
        int step;
    };
    static const float kBlurW0 = 0.2270270270f, kBlurW1 = 0.3162162162f, kBlurW3 = 0.0702702703f;

    void backgroundRows(void *ctx, int part, int worker) {
        (void)worker;
        Background &g = *static_cast<Background*>(ctx);
        const int W = g.W, H = g.H;
        const int y0 = part * 16, y1 = min(H, y0 + 16);
        for (int y = y0; y < y1; y++) {
            switch (g.step) {
                case 0 : {
                    // the picture scaled to the square (a box over each texel's share of
                    // it), as luminance
                    const int sy0 = y * g.sh / H, sy1 = max(sy0 + 1, (y + 1) * g.sh / H);
                #if defined(__riscv_vector)
                    // the rows' luminance, summed a pixel at a time across (loads in a
                    // row); then each texel's box of it, gathered
                    float acc[1280];
                    const int sw = min(g.sw, 1280);
                    for (int x = 0; x < sw;) {
                        const size_t vl = __riscv_vsetvl_e32m4(size_t(sw - x));
                        vfloat32m4_t sum = __riscv_vfmv_v_f_f32m4(0.0f, vl);
                        for (int yy = sy0; yy < sy1; yy++) {
                            const vuint32m4_t c = __riscv_vle32_v_u32m4(g.src + yy * g.pitch + x, vl);
                            auto ch = [&](int sh) { return __riscv_vfcvt_f_xu_v_f32m4(__riscv_vand_vx_u32m4(__riscv_vsrl_vx_u32m4(c, size_t(sh), vl), 0xFF, vl), vl); };
                            sum = __riscv_vfmacc_vf_f32m4(sum, 0.299f, ch(0), vl);
                            sum = __riscv_vfmacc_vf_f32m4(sum, 0.587f, ch(8), vl);
                            sum = __riscv_vfmacc_vf_f32m4(sum, 0.114f, ch(16), vl);
                        }
                        __riscv_vse32_v_f32m4(acc + x, sum, vl);
                        x += int(vl);
                    }
                    const int most = (sw + W - 1) / W + 1;
                    for (int x = 0; x < W;) {
                        const size_t vl = __riscv_vsetvl_e32m4(size_t(W - x));
                        const vuint32m4_t xi = __riscv_vadd_vx_u32m4(__riscv_vid_v_u32m4(vl), uint32(x), vl);
                        const vuint32m4_t s0 = __riscv_vdivu_vx_u32m4(__riscv_vmul_vx_u32m4(xi, uint32(sw), vl), uint32(W), vl);
                        const vuint32m4_t s1 = __riscv_vmaxu_vv_u32m4(__riscv_vadd_vx_u32m4(s0, 1, vl),
                            __riscv_vdivu_vx_u32m4(__riscv_vmul_vx_u32m4(__riscv_vadd_vx_u32m4(xi, 1, vl), uint32(sw), vl), uint32(W), vl), vl);
                        const vuint32m4_t n = __riscv_vsub_vv_u32m4(s1, s0, vl);
                        vfloat32m4_t sum = __riscv_vfmv_v_f_f32m4(0.0f, vl);
                        for (int j = 0; j < most; j++) {
                            const vbool8_t past = __riscv_vmsltu_vx_u32m4_b8(n, uint32(j + 1), vl);     // j >= n
                            const vuint32m4_t at = __riscv_vsll_vx_u32m4(__riscv_vadd_vx_u32m4(s0, uint32(j), vl), 2, vl);
                            sum = __riscv_vfadd_vv_f32m4_mu(__riscv_vmnot_m_b8(past, vl), sum, sum, __riscv_vluxei32_v_f32m4_m(__riscv_vmnot_m_b8(past, vl), acc, at, vl), vl);
                        }
                        const vfloat32m4_t cnt = __riscv_vfmul_vf_f32m4(__riscv_vfcvt_f_xu_v_f32m4(n, vl), float(sy1 - sy0), vl);
                        __riscv_vse32_v_f32m4(g.lum + y * W + x, __riscv_vfdiv_vv_f32m4(sum, cnt, vl), vl);
                        x += int(vl);
                    }
                    break;
                #endif
                    for (int x = 0; x < W; x++) {
                        const int sx0 = x * g.sw / W, sx1 = max(sx0 + 1, (x + 1) * g.sw / W);
                        float sum = 0.0f;
                        for (int yy = sy0; yy < sy1; yy++)
                            for (int xx = sx0; xx < sx1; xx++) {
                                const uint32 c = g.src[yy * g.pitch + xx];
                                sum += 0.299f * float(c & 0xFF) + 0.587f * float((c >> 8) & 0xFF) + 0.114f * float((c >> 16) & 0xFF);
                            }
                        g.lum[y * W + x] = sum / float((sx1 - sx0) * (sy1 - sy0));
                    }
                    break;
                }
                case 1 : case 3 : {
                    // across: 5 taps (0, +-1, +-3); the ends clamped, the rest in lanes
                    const float *l = g.lum + y * W;
                    float *t = g.tmp + y * W;
                    auto at = [&](int x) { return l[clamp(x, 0, W - 1)]; };
                    for (int x = 0; x < 3; x++) t[x] = at(x) * kBlurW0 + (at(x - 1) + at(x + 1)) * kBlurW1 + (at(x - 3) + at(x + 3)) * kBlurW3;
                    for (int x = W - 3; x < W; x++) t[x] = at(x) * kBlurW0 + (at(x - 1) + at(x + 1)) * kBlurW1 + (at(x - 3) + at(x + 3)) * kBlurW3;
                #if defined(__riscv_vector)
                    for (int x = 3; x < W - 3;) {
                        const size_t vl = __riscv_vsetvl_e32m4(size_t(W - 3 - x));
                        auto ld = [&](int o) { return __riscv_vle32_v_f32m4(l + x + o, vl); };
                        vfloat32m4_t v = __riscv_vfmul_vf_f32m4(ld(0), kBlurW0, vl);
                        v = __riscv_vfmacc_vf_f32m4(v, kBlurW1, __riscv_vfadd_vv_f32m4(ld(-1), ld(1), vl), vl);
                        v = __riscv_vfmacc_vf_f32m4(v, kBlurW3, __riscv_vfadd_vv_f32m4(ld(-3), ld(3), vl), vl);
                        __riscv_vse32_v_f32m4(t + x, v, vl);
                        x += int(vl);
                    }
                #else
                    for (int x = 3; x < W - 3; x++) t[x] = l[x] * kBlurW0 + (l[x - 1] + l[x + 1]) * kBlurW1 + (l[x - 3] + l[x + 3]) * kBlurW3;
                #endif
                    break;
                }
                case 2 : case 4 : {
                    // down: the rows 0, +-1, +-3 (clamped), in lanes along them
                    const float *r0 = g.tmp + y * W;
                    const float *m1 = g.tmp + clamp(y - 1, 0, H - 1) * W, *p1 = g.tmp + clamp(y + 1, 0, H - 1) * W;
                    const float *m3 = g.tmp + clamp(y - 3, 0, H - 1) * W, *p3 = g.tmp + clamp(y + 3, 0, H - 1) * W;
                    float *d = g.lum + y * W;
                #if defined(__riscv_vector)
                    for (int x = 0; x < W;) {
                        const size_t vl = __riscv_vsetvl_e32m4(size_t(W - x));
                        vfloat32m4_t v = __riscv_vfmul_vf_f32m4(__riscv_vle32_v_f32m4(r0 + x, vl), kBlurW0, vl);
                        v = __riscv_vfmacc_vf_f32m4(v, kBlurW1, __riscv_vfadd_vv_f32m4(__riscv_vle32_v_f32m4(m1 + x, vl), __riscv_vle32_v_f32m4(p1 + x, vl), vl), vl);
                        v = __riscv_vfmacc_vf_f32m4(v, kBlurW3, __riscv_vfadd_vv_f32m4(__riscv_vle32_v_f32m4(m3 + x, vl), __riscv_vle32_v_f32m4(p3 + x, vl), vl), vl);
                        __riscv_vse32_v_f32m4(d + x, v, vl);
                        x += int(vl);
                    }
                #else
                    for (int x = 0; x < W; x++) d[x] = r0[x] * kBlurW0 + (m1[x] + p1[x]) * kBlurW1 + (m3[x] + p3[x]) * kBlurW3;
                #endif
                    break;
                }
                case 5 : {
                    // grayed: luminance x 0.75, 0.75, 1.0
                    // (a render target's rows, as GL's: the bottom one first)
                    const float *l = g.lum + y * W;
                    uint32 *o = g.out + (H - 1 - y) * W;
                #if defined(__riscv_vector)
                    for (int x = 0; x < W;) {
                        const size_t vl = __riscv_vsetvl_e32m4(size_t(W - x));
                        const vfloat32m4_t v = __riscv_vfmin_vf_f32m4(__riscv_vfmax_vf_f32m4(__riscv_vle32_v_f32m4(l + x, vl), 0.0f, vl), 255.0f, vl);
                        const vuint32m4_t b = __riscv_vfcvt_rtz_xu_f_v_u32m4(v, vl);
                        const vuint32m4_t gg = __riscv_vfcvt_rtz_xu_f_v_u32m4(__riscv_vfmul_vf_f32m4(v, 0.75f, vl), vl);
                        __riscv_vse32_v_u32m4(o + x, __riscv_vor_vx_u32m4(__riscv_vor_vv_u32m4(__riscv_vmul_vx_u32m4(gg, 0x0101u, vl),
                                              __riscv_vsll_vx_u32m4(b, 16, vl), vl), 0xFF000000u, vl), vl);
                        x += int(vl);
                    }
                #else
                    for (int x = 0; x < W; x++) {
                        const uint32 gg = uint32(clamp(l[x] * 0.75f, 0.0f, 255.0f)), b = uint32(clamp(l[x], 0.0f, 255.0f));
                        o[x] = CONV_COLOR(gg, gg, b);
                    }
                #endif
                    break;
                }
            }
        }
    }

    void captureBackground(Texture *dst) {
        if (!dst || !dst->memory) return;
        const int W = dst->width, H = dst->height;
        uint32 *out = (uint32*)dst->memory;
        if (!swLastColor) { memset(out, 0, size_t(W) * H * 4); return; }
        const uint64 t0 = plat_time_us();
        Background g;
        g.src = swLastColor;  g.pitch = swLastPitch;  g.sw = Core::width;  g.sh = Core::height;
        g.lum = new float[W * H];  g.tmp = new float[W * H];  g.out = out;  g.W = W;  g.H = H;
        // the picture; the blur, twice (the GL path blurs once at half this size:
        // twice here at the full one is the same spread); grayed
        for (g.step = 0; g.step < 6; g.step++) plat_parallel(backgroundRows, &g, (H + 15) / 16);
        delete[] g.lum;
        delete[] g.tmp;
        char line[80];
        snprintf(line, sizeof(line), "gapi: the inventory's background in %d us", int(plat_time_us() - t0));
        plat_log(line);
    }

// ---- the device -------------------------------------------------------------------
    void init() {
        fxCausticsVertex = plat_setting("caustics_vertex", 1);
        fxCausticsPixel  = plat_setting("caustics_pixel", 1);
        fxWobble         = plat_setting("wobble", 1);
        fxRipple         = plat_setting("ripple", 1);
        fxTest           = plat_setting("water_test", 0);
        fxFade           = plat_setting("anim_fade", 1);
        lightGamma       = float(plat_setting("lighting.gamma", 50)) * 0.01f;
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
            for (int k = 0; k < V_COUNT; k++) delete[] workers[i].sv[k];
        }
        delete[] frameTParts;
        delete[] workers;
        delete[] frameRecs;
        delete[] frameItems;
        delete[] frameVerts;
        delete[] frameIdx;
        delete[] frameNextTC;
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

        // a face is FLAT (one palette colour, the game's untextured faces) where its
        // first vertex's colour.w is 142, face by face (a mesh may have both: the
        // compass's dial is a texture, its case flat); a draw with a tile bound is
        // TILE but for those
        Draw d;
        const bool colored = vb[ib[0]].color.w == 142;
        Texture *tex = (Texture*)Core::active.textures[0];
        if (curTile) {
            d.mode = ra::TILE;
            d.tex  = mipOf(curTile);
        } else if (colored) {
            d.mode = ra::FLAT;
            d.tex  = NULL;
        } else if (tex && tex->memory && !(tex->opt & OPT_PROXY)) {
            d.mode = ra::RGBA;
            d.tex  = tex->memory;
        } else {
            stats.dips[3]++;
            return;
        }
        stats.dips[d.mode]++;
        {
            // (measuring: the `dump` setting, N: frame N's draws, each a line)
            static int dumpAt = -1;
            if (dumpAt < 0) dumpAt = plat_setting("dump", 0);
            if (dumpAt && stats.frames + 1 == dumpAt) {
                char line[200];
                const Vertex &v0 = vb[ib[0]];
                const mat4 pm = mViewProj * mModel;
                snprintf(line, sizeof(line), "dip: mode %d tile %d blend %d shader %d pass %d tris %d colour %d,%d,%d,%d tc %d,%d depth %d%d cull %d w-row %.3g,%.3g,%.3g,%.3g",
                         d.mode, curTile ? 1 : 0, blendMode, shaderType, int(Core::pass), range.iCount / 3,
                         v0.color.x, v0.color.y, v0.color.z, v0.color.w, v0.texCoord.x, v0.texCoord.y,
                         depthTest ? 1 : 0, depthWrite ? 1 : 0, cullMode, pm.e30, pm.e31, pm.e32, pm.e33);
                plat_log(line);
            }
        }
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
        d.soft = false;
        d.fade = false;

        grow(frameRecs, frameRecCap, frameRecCount + 1);
        const int k = frameRecCount++;
        Rec &r = frameRecs[k];
        r.d        = d;
        r.colored  = colored || d.mode == ra::TILE;     // its faces' colour.w to be looked at
        r.anim     = false;
        r.fadeK    = 0;
        r.mayWarp  = d.mode != ra::RGBA && shaderType != 0 /* Shader::SPRITE: shader.h comes after this file */ &&
                     (Core::pass == Core::passCompose || Core::pass == Core::passAmbient);
        r.shading  = swShading;
        r.cull     = cullMode;
        r.alphaMat = clamp(active.material.w, 0.0f, 1.0f);
        // viewport x view-projection x model: clip space with x/w, y/w in pixels
        const short4 &vp = swViewport;
        r.m.viewport(float(vp.x), float(Core::height - vp.y), float(vp.z), -float(vp.w), 0.0f, 1.0f);
        r.m = r.m * mViewProj * mModel;
        r.flatW = fabsf(r.m.e30) + fabsf(r.m.e31) + fabsf(r.m.e32) < 1e-6f * fabsf(r.m.e33);
        setupLighting(r.ls);
        frameUnderwater |= r.ls.uw;
        r.sway = fxWobble && (viewUnderwater || fxTest) && Core::pass == Core::passCompose && !r.flatW;
        r.swim = fxWobble && !(viewUnderwater || fxTest) && r.ls.uw && !r.flatW && d.mode == ra::TILE;
        frameSway |= r.sway;

        // the vertices it names (a room's are a run of the level's one mesh)
        int minIndex = 65535, maxIndex = 0;
        for (int i = 0; i < range.iCount; i++) {
            minIndex = min(minIndex, int(ib[i]));
            maxIndex = max(maxIndex, int(ib[i]));
        }
        r.iCount = range.iCount;
        r.vMin   = minIndex;
        r.vCount = maxIndex - minIndex + 1;
        if (mesh->dynamic) {
            // the game rewrites a dynamic mesh between draws: this draw's part, copied
            grow(frameVerts, frameVertCap, frameVertCount + r.vCount);
            grow(frameIdx, frameIdxCap, frameIdxCount + r.iCount);
            ra::copy(frameVerts + frameVertCount, vb + minIndex, sizeof(Vertex) * r.vCount);
            if (animNextVB) {
                // an animated texture's faces: their next frame's coordinates beside them
                grow(frameNextTC, frameNextCap, frameVertCount + r.vCount);
                const ::Vertex *nv = animNextVB + range.vStart + minIndex;
                for (int i = 0; i < r.vCount; i++) frameNextTC[frameVertCount + i] = nv[i].texCoord;
                r.anim  = true;
                r.fadeK = uint8(clamp(animPhase, 0.0f, 1.0f) * 128.0f);
            }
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
        r.tFirst = r.tCount = 0;
        animNextVB = NULL;                // (handed over for this draw alone)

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
