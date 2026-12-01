#ifndef H_GAPI_HV
#define H_GAPI_HV
// gapi_hv.h -- OpenLara's graphics for Hira-V: the game's GAPI, in place of
// gapi/sw.h (core.h includes this for _OS_HIRAV), over sw3dr.lib, Hira-V's software
// 3D renderer (lib/sw3dr/sw3dr.hpp, docs/sw3dr.md; Hira-V, not part of OpenLara).
//
// The game draws as it would on any fixed-function GPU (FFP: the PSP's and the old
// software renderer's path) -- 8-bit texture tiles, render states, a model matrix
// and up to four lights per draw. Each draw (DIP) becomes one of the library's: its
// state (the matrix, the texture, the render states, the effects) and, as its user
// bytes, what OpenLara's own VERTEX STAGE needs (OlDraw: the lights and the eye in
// the model's space, the material, the fog). The library records it; at endFrame it
// prepares the frame on every drawing thread (plat_parallel, through OlJobs) -- each
// block of vertices through the stage (vertexBlock(): lit as the game's GL shaders
// light them, in the vector unit), each face asked about by the stage's face hook
// (OlStage::face: flat faces, the water's soft surface) -- and draws it in bands of
// rows, the picture the one a single thread would draw.
//
// What the old renderer could not draw and this does: RGBA textures (the title's
// picture, the video's frames, the black and white textures), depth, alpha and
// blending, faces that cross the near plane (they were dropped whole), the
// trapezoid warp of room quads (the GL path's projective texCoord.zw), the GL
// path's light and fog, and without the shading table's 32 steps.
#include <stddef.h>
#include "core.h"
#include "sw3dr/sw3dr.hpp"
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
    uint8   swCaustic[sw3dr::kCausticSize * sw3dr::kCausticSize];
    bool    frameUnderwater = false;      // a draw under water this frame: the caustics made
    // THE VIEW UNDER WATER sways: each row of the picture shifted across by a wave down
    // the screen (sw3dr::FX_SWAY), made once a frame when a draw sways
    int16   *swSway = NULL;  int swSwayCap = 0;
    bool    frameSway = false;

    sw3dr::Context *swr = NULL;          // the renderer (init)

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
    // THE TILES, as the library's mip-mapped textures: each tile the game binds, 8-bit
    // through the level's palette (index 0 its hole), made the first time it is drawn
    // and kept until the next level's palette (initPalette). A water room's tint and
    // the light are the rasterizer's, per pixel.
    struct TileTex { const Tile8 *tile; sw3dr::Texture *tex; };
    TileTex *swMips = NULL;  int swMipCount = 0, swMipCap = 0, swMipLast = 0;

    inline sw3dr::TextureDesc tileDesc() {
        sw3dr::TextureDesc d = { 256, 256, sw3dr::INDEX8, sw3dr::MIPMAPS, swPaletteColor };
        return d;
    }

    const sw3dr::Texture *mipOf(const Tile8 *tile) {
        if (swMipLast < swMipCount && swMips[swMipLast].tile == tile) return swMips[swMipLast].tex;
        for (int i = 0; i < swMipCount; i++)
            if (swMips[i].tile == tile) { swMipLast = i; return swMips[i].tex; }
        grow(swMips, swMipCap, swMipCount + 1);
        TileTex &m = swMips[swMipCount];
        m.tile = tile;
        m.tex  = swr->texture(tileDesc(), tile->index);
        swMipLast = swMipCount++;
        return m.tex;
    }

    // Every tile's mip chain at once, as the level loads, on all the drawing threads
    // (made as a tile is first drawn instead, a new one stopped the game for it)
    void prepareTiles(const Tile8 *tiles, int count) {
        if (count <= 0) return;
        grow(swMips, swMipCap, swMipCount + count);
        sw3dr::TextureDesc *d = new sw3dr::TextureDesc[count];
        const void **px = new const void*[count];
        sw3dr::Texture **out = new sw3dr::Texture*[count];
        for (int i = 0; i < count; i++) { d[i] = tileDesc(); px[i] = tiles[i].index; }
        const uint64 t0 = plat_time_us();
        swr->textures(count, d, px, out);
        for (int i = 0; i < count; i++) { swMips[swMipCount + i].tile = tiles + i; swMips[swMipCount + i].tex = out[i]; }
        swMipCount += count;
        delete[] d;  delete[] px;  delete[] out;
        char line[80];
        snprintf(line, sizeof(line), "gapi: %d tiles' mip chains in %d ms", count, int((plat_time_us() - t0) / 1000));
        plat_log(line);
    }

    void freeMips() {
        for (int i = 0; i < swMipCount; i++) delete swMips[i].tex;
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
        sw3dr::Texture *sw;               // the library's: plain, its texels `memory` where they are

        Texture(int width, int height, int depth, uint32 opt) : memory(0), width(width), height(height), origWidth(width), origHeight(height), fmt(FMT_RGBA), opt(opt), sw(0) {}

        void init(void *data) {
            ASSERT((opt & OPT_PROXY) == 0);
            opt &= ~(OPT_CUBEMAP | OPT_MIPMAPS);
            memory = new uint8[width * height * 4];
            if (data)
                update(data);
            else
                memset(memory, 0, width * height * 4);
            sw3dr::TextureDesc d = { uint16(width), uint16(height), sw3dr::RGBA8, sw3dr::BORROW, NULL };
            sw = swr ? swr->texture(d, memory) : NULL;
        }

        void deinit() {
            delete sw;
            if (memory) delete[] memory;
        }

        void generateMipMap() {}

        void update(void *data) {
            sw3dr::copy(memory, data, width * height * 4);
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
    // into b; a coloured one (mist, sand, the water's) is mixed per pixel (sw3dr::FOG).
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

// ---- a draw, for the stage ----------------------------------------------------------
    // What OpenLara's vertex stage needs of a draw, beside the library's state: its user
    // bytes (copied by the library at the draw)
    enum { M_TILE = 0, M_FLAT = 1, M_RGBA = 2 };
    struct OlDraw {
        LightSetup    ls;
        uint8         mode;               // M_TILE (a tile), M_FLAT (the level's untextured faces), M_RGBA
        bool          colored;            // its faces' colour.w looked at (142: a flat face)
        bool          shading;
        bool          swim;               // `wobble`: under water, seen from above: its texture swims
        bool          anim;               // `anim_fade`: its next frames in frameNextTC, at tcBase + index
        bool          soft;               // a tile, blended, a room's: a face lying flat is the water's surface
        float         alphaMat;
        int           tcBase;
        uint16        tw, th;             // M_RGBA: the texture's size
    };
    short4 *frameNextTC = NULL; int frameNextCount = 0, frameNextCap = 0;    // animated draws' next frames' coordinates

// ---- OpenLara's vertex stage ----------------------------------------------------------
    // A vertex, by the scalar code (the vector unit's, vertexBlock(), does the same)
    void vertexOne(const OlDraw &r, const sw3dr::State &st, const Vertex &v, float *const *out, int at) {
        using namespace sw3dr;
        float o[kAttrs];
        const float *m = st.m;
        const float px = float(v.coord.x), py = float(v.coord.y), pz = float(v.coord.z);
        for (int k = 0; k < 4; k++) o[A_X + k] = m[4 * k] * px + m[4 * k + 1] * py + m[4 * k + 2] * pz + m[4 * k + 3];
        o[A_WX] = o[A_WZ] = o[A_CW] = o[A_WW] = 0.0f;    // (the water's effects: the vector unit's alone)
        if (r.mode == M_RGBA) {
            o[A_U] = float(v.texCoord.x) * (1.0f / 32767.0f) * float(r.tw);
            o[A_V] = float(v.texCoord.y) * (1.0f / 32767.0f) * float(r.th);
        } else {
            o[A_U] = float(v.texCoord.x) + 0.5f;     // texel centres: the corners are the first and last texels
            o[A_V] = float(v.texCoord.y) + 0.5f;
        }
        o[A_QU] = (v.texCoord.z > 0) ? float(v.texCoord.z) * (1.0f / 32767.0f) : 1.0f;
        o[A_QV] = (v.texCoord.w > 0) ? float(v.texCoord.w) * (1.0f / 32767.0f) : 1.0f;
        if (r.mode == M_RGBA && r.ls.type == 1) {
            // a FLASH's colour, as the GL path's: the vertex colour x material.x x 2
            // + material.w (the blob shadow under a model: a multiply, darkest in
            // the middle)
            o[A_L] = 128.0f;
            o[A_F] = 1.0f;
            const float k = r.ls.matX * 2.0f * (1.0f / 255.0f), add = r.ls.matW;
            o[A_R] = clamp(float(v.color.x) * k + add, 0.0f, 1.0f) * 255.0f;
            o[A_G] = clamp(float(v.color.y) * k + add, 0.0f, 1.0f) * 255.0f;
            o[A_B] = clamp(float(v.color.z) * k + add, 0.0f, 1.0f) * 255.0f;
            o[A_A] = 255.0f;
        } else if (r.mode == M_RGBA) {
            o[A_L] = 128.0f;
            o[A_F] = 1.0f;
            o[A_R] = float(v.light.x);  o[A_G] = float(v.light.y);  o[A_B] = float(v.light.z);
            o[A_A] = float(v.light.w) * r.alphaMat;
        } else {
            if (r.shading)
                shade(r.ls, v, r.mode == M_FLAT || v.color.w == 142 || (v.color.x == 255 && v.color.y == 255 && v.color.z == 255), o[A_L], o[A_F]);
            else {
                o[A_L] = 128.0f;                       // unshaded: the palette as it is
                o[A_F] = 1.0f;
            }
            o[A_R] = o[A_G] = o[A_B] = 255.0f;
            o[A_A] = float(v.light.w) * r.alphaMat;
        }
        o[A_U2] = o[A_U];  o[A_V2] = o[A_V];          // (and the crossfade)
        for (int k = 0; k < kAttrs; k++) out[k][at] = o[k];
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
    void vertexBlock(const OlDraw &r, const sw3dr::State &state, const Vertex *vb, int n, float *const *out, const short4 *tc) {
        const LightSetup &ls = r.ls;
        const float *m = state.m;
        const bool rgba = r.mode == M_RGBA, flash = rgba && ls.type == 1, shaded = !rgba && r.shading;
        const float tus = float(r.tw) * (1.0f / 32767.0f), tvs = float(r.th) * (1.0f / 32767.0f);
        float *const *o = out;
        const char *src = reinterpret_cast<const char*>(vb);
        const ptrdiff_t st = ptrdiff_t(sizeof(Vertex));
        // each pass's vertices first copied whole, loads in a row (the vector unit's
        // strided loads take their cache misses one element at a time: from memory
        // the vertices cost ~4x what they do from the cache). A pass is at most kHere
        // vertices, whatever the VLEN: e32m2 holds 32 at VLEN 512 and 64 at the K3's
        // 1024, which overran a 32-vertex buffer here (the stack, a return address:
        // the K3's first run at 1024, 2026-11-26)
        constexpr size_t kHere = 64;
        Vertex here[kHere];
        for (int i = 0; i < n;) {
            const size_t left = size_t(n - i);
            const size_t vl = __riscv_vsetvl_e32m2(left < kHere ? left : kHere);
            sw3dr::copy(here, src + size_t(i) * sizeof(Vertex), vl * sizeof(Vertex));
            const char *q = reinterpret_cast<const char*>(here);
            auto s16 = [&](size_t off) {
                return __riscv_vfwcvt_f_x_v_f32m2(__riscv_vlse16_v_i16m1(reinterpret_cast<const int16_t*>(q + off), st, vl), vl);
            };
            auto word = [&](size_t off) { return __riscv_vlse32_v_u32m2(reinterpret_cast<const uint32_t*>(q + off), st, vl); };
            auto byte = [&](VU w, int k) {
                return __riscv_vfcvt_f_xu_v_f32m2(__riscv_vand_vx_u32m2(__riscv_vsrl_vx_u32m2(w, size_t(8 * k), vl), 0xFF, vl), vl);
            };
            auto put = [&](int k, VF v) { __riscv_vse32_v_f32m2(o[k] + i, v, vl); };
            // the position: m x (p, 1) (the library places it on the screen)
            const size_t pc = offsetof(Vertex, coord), pn = offsetof(Vertex, normal), pt = offsetof(Vertex, texCoord);
            const VF px = s16(pc), py = s16(pc + 2), pz = s16(pc + 4);
            auto row = [&](float a, float b, float c, float e) {
                return __riscv_vfmacc_vf_f32m2(__riscv_vfmacc_vf_f32m2(__riscv_vfmacc_vf_f32m2(vsplat(e, vl), a, px, vl), b, py, vl), c, pz, vl);
            };
            const VF cx = row(m[0], m[1], m[2], m[3]), cy = row(m[4], m[5], m[6], m[7]);
            const VF cz = row(m[8], m[9], m[10], m[11]), cw = row(m[12], m[13], m[14], m[15]);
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
                put(sw3dr::A_WX, wx);  put(sw3dr::A_WZ, wz);  put(sw3dr::A_CW, vsplat(0.0f, vl));
            }
            put(sw3dr::A_X, cx);  put(sw3dr::A_Y, cy);  put(sw3dr::A_Z, cz);  put(sw3dr::A_W, cw);
            // seen from above, what is under water swims: its texture as far as its depth
            // below the surface says (none at it: no seam at the waterline), 1.125 texels
            // 256 units down and below
            if (r.swim)
                put(sw3dr::A_WW, __riscv_vfmul_vf_f32m2(vclamp(__riscv_vfmul_vf_f32m2(__riscv_vfsub_vf_f32m2(wy, ls.waterY, vl), 1.0f / 256.0f, vl), 0.0f, 1.0f, vl), 1.125f, vl));
            // the texture coordinates and their warp
            const VF tx = s16(pt), ty = s16(pt + 2), tz = s16(pt + 4), tw = s16(pt + 6);
            put(sw3dr::A_U, rgba ? __riscv_vfmul_vf_f32m2(tx, tus, vl) : __riscv_vfadd_vf_f32m2(tx, 0.5f, vl));
            put(sw3dr::A_V, rgba ? __riscv_vfmul_vf_f32m2(ty, tvs, vl) : __riscv_vfadd_vf_f32m2(ty, 0.5f, vl));
            put(sw3dr::A_QU, __riscv_vfmerge_vfm_f32m2(__riscv_vfmul_vf_f32m2(tz, 1.0f / 32767.0f, vl), 1.0f, __riscv_vmfle_vf_f32m2_b16(tz, 0.0f, vl), vl));
            put(sw3dr::A_QV, __riscv_vfmerge_vfm_f32m2(__riscv_vfmul_vf_f32m2(tw, 1.0f / 32767.0f, vl), 1.0f, __riscv_vmfle_vf_f32m2_b16(tw, 0.0f, vl), vl));
            if (tc) {
                // the next frame's coordinates (an animated texture), as the frame's
                const int16_t *t16 = reinterpret_cast<const int16_t*>(tc + i);
                put(sw3dr::A_U2, __riscv_vfadd_vf_f32m2(__riscv_vfwcvt_f_x_v_f32m2(__riscv_vlse16_v_i16m1(t16, 8, vl), vl), 0.5f, vl));
                put(sw3dr::A_V2, __riscv_vfadd_vf_f32m2(__riscv_vfwcvt_f_x_v_f32m2(__riscv_vlse16_v_i16m1(t16 + 1, 8, vl), vl), 0.5f, vl));
            }
            // the light and the colour
            const VU col = word(offsetof(Vertex, color)), lit = word(offsetof(Vertex, light));
            VF l = vsplat(128.0f, vl), f = vsplat(1.0f, vl);
            if (flash) {
                const float k = ls.matX * 2.0f * (1.0f / 255.0f), add = ls.matW;
                auto ch = [&](int c) { return __riscv_vfmul_vf_f32m2(vclamp(__riscv_vfmadd_vf_f32m2(byte(col, c), k, vsplat(add, vl), vl), 0.0f, 1.0f, vl), 255.0f, vl); };
                put(sw3dr::A_R, ch(0));  put(sw3dr::A_G, ch(1));  put(sw3dr::A_B, ch(2));  put(sw3dr::A_A, vsplat(255.0f, vl));
            } else if (rgba) {
                put(sw3dr::A_R, byte(lit, 0));  put(sw3dr::A_G, byte(lit, 1));  put(sw3dr::A_B, byte(lit, 2));
                put(sw3dr::A_A, __riscv_vfmul_vf_f32m2(byte(lit, 3), r.alphaMat, vl));
            } else {
                if (shaded) {
                    // shade(): the normal made unit; the diffuse; the light by the kind
                    VF nx = s16(pn), ny = s16(pn + 2), nz = s16(pn + 4);
                    const VF nl2 = __riscv_vfmacc_vv_f32m2(__riscv_vfmacc_vv_f32m2(__riscv_vfmul_vv_f32m2(nx, nx, vl), ny, ny, vl), nz, nz, vl);
                    const VF ni = __riscv_vfmerge_vfm_f32m2(vrsqrt(nl2, vl), 0.0f, __riscv_vmfle_vf_f32m2_b16(nl2, 0.0f, vl), vl);
                    nx = __riscv_vfmul_vv_f32m2(nx, ni, vl);  ny = __riscv_vfmul_vv_f32m2(ny, ni, vl);  nz = __riscv_vfmul_vv_f32m2(nz, ni, vl);
                    VF dif = __riscv_vfmul_vf_f32m2(__riscv_vfadd_vv_f32m2(__riscv_vfadd_vv_f32m2(byte(col, 0), byte(col, 1), vl), byte(col, 2), vl), 1.0f / 765.0f, vl);
                    if (r.mode == M_FLAT) dif = vsplat(1.0f, vl);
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
                            put(sw3dr::A_CW, __riscv_vfmerge_vfm_f32m2(kw, 0.0f, __riscv_vmnot_m_b16(below, vl), vl));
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
                put(sw3dr::A_R, vsplat(255.0f, vl));  put(sw3dr::A_G, vsplat(255.0f, vl));  put(sw3dr::A_B, vsplat(255.0f, vl));
                put(sw3dr::A_A, __riscv_vfmul_vf_f32m2(byte(lit, 3), r.alphaMat, vl));
            }
            put(sw3dr::A_L, l);
            put(sw3dr::A_F, f);
            i += int(vl);
        }
    }
#else
    void vertexBlock(const OlDraw &r, const sw3dr::State &st, const Vertex *vb, int n, float *const *out, const short4 *tc) {
        (void)tc;
        for (int i = 0; i < n; i++) vertexOne(r, st, vb[i], out, i);
    }
#endif

    struct OlStage : sw3dr::VertexStage {
        // a block of a draw's vertices: lit (vertexBlock()), with the next frame's
        // coordinates of an animated draw beside them
        void shade(const sw3dr::VertexBlock &b) const {
            const OlDraw &r = *static_cast<const OlDraw*>(b.user);
            const short4 *tc = r.anim && !b.index ? frameNextTC + r.tcBase + b.first : NULL;
            vertexBlock(r, *b.state, reinterpret_cast<const Vertex*>(b.vertices), b.n, b.out, tc);
        }
        // a face: FLAT where its first vertex's colour.w is 142 (one palette colour, the
        // game's untextured faces: a mesh may have both -- the compass's dial a texture,
        // its case flat); a room's blended face lying flat -- the water's surface -- fades
        // at its texture's edges (and ripples), a standing one (leaves, grates) keeps them sharp
        void face(sw3dr::Face &f) const {
            const OlDraw &r = *static_cast<const OlDraw*>(f.user);
            const Vertex *vb = reinterpret_cast<const Vertex*>(f.vertices);
            const Vertex &v0 = vb[f.i0];
            const bool flatFace = r.mode == M_FLAT || (r.colored && v0.color.w == 142);
            if (flatFace) {
                f.flat  = true;
                f.color = swPaletteColor[v0.color.x];
            }
            f.soft = false;
            if (!flatFace && r.soft) {
                const short4 &p0 = v0.coord, &p1 = vb[f.i1].coord, &p2 = vb[f.i2].coord;
                const vec3 e1 = vec3(float(p1.x - p0.x), float(p1.y - p0.y), float(p1.z - p0.z));
                const vec3 e2 = vec3(float(p2.x - p0.x), float(p2.y - p0.y), float(p2.z - p0.z));
                const vec3 nn = e1.cross(e2);
                f.soft = nn.y * nn.y > 0.8f * nn.length2();
            }
            if (!f.soft) f.fx &= uint8(~sw3dr::FX_RIPPLE);
        }
    } olStage;

    // The drawing threads, as the library's: plat_parallel (the stall watch told what they do)
    struct OlJobs : sw3dr::Jobs {
        int  workers() const { return plat_workers(); }
        void run(void (*fn)(void *, int, int), void *ctx, int parts) { plat_parallel(fn, ctx, parts); }
        void doing(const char *what) { plat_doing(what, NULL); }
        void done() { plat_done(); }
    } olJobs;

// ---- the frame ------------------------------------------------------------------------
    // What the frames were, every 300: the draws by mode, what became of the faces, and
    // the time of each step.
    struct Stats { int frames, dips[4]; uint64 recordUs, prepareUs, rasterUs; } stats;

    void flush() {
        if (!swColor) return;
        // this frame's caustics, when anything is under water; the rows' sway
        if (frameUnderwater && fxCausticsPixel) sw3dr::make_caustics(swCaustic, Core::params.x * 1.6f);
        if (frameSway) {
            const float A = 1.97f * float(Core::width) / 640.0f, t = Core::params.x;
            for (int y = 0; y < Core::height; y++) {
                const float v = A * sinf(float(y) * 0.035f + t * 3.3f);
                swSway[y] = int16(v < 0.0f ? -int(-v + 0.5f) : int(v + 0.5f));
            }
        }
        frameSway = false;
        frameUnderwater = false;
        const sw3dr::Stats st = swr->end();
        frameNextCount = 0;
        stats.recordUs += st.record_us;
        stats.prepareUs += st.prepare_us;
        stats.rasterUs  += st.draw_us;
        if (++stats.frames % 300 == 0) {
            char line[240];
            snprintf(line, sizeof(line), "gapi: last frame: draws tile %d flat %d rgba %d none %d; %d triangles (%d culled, %d clipped), %d commands",
                     stats.dips[0], stats.dips[1], stats.dips[2], stats.dips[3], int(st.triangles), int(st.culled), int(st.clipped), int(st.commands));
            plat_log(line);
            snprintf(line, sizeof(line), "gapi: a frame: recorded %d us, prepared %d us, drawn %d us",
                     int(stats.recordUs / 300), int(stats.prepareUs / 300), int(stats.rasterUs / 300));
            plat_log(line);
            stats.recordUs = stats.prepareUs = stats.rasterUs = 0;
        }
        memset(stats.dips, 0, sizeof(stats.dips));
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
        // the renderer: drawn by the vector unit (`vector`), filtered (`filter`), mip-mapped
        // (`mipmap`), and for measuring `replay` (frame N drawn again, whole and in parts)
        sw3dr::Config cfg;
        cfg.band_rows = 8;
        cfg.vector    = plat_setting("vector", 1) != 0;
        cfg.filter    = plat_setting("filter", 1) != 0;
        cfg.mip_max   = plat_setting("mipmap", 1) ? 4 : 0;
        cfg.replay    = plat_setting("replay", 0);
        cfg.log       = plat_log;
        // the engine, by the vector length (`accel.rvv.vlen`: docs/sw3dr.md 7c): the K3's 256 or 1024,
        // the Blackhole's 512, or none -- sw3dr.lib pins the game to that kind of hart and says so
        cfg.vlen      = plat_setting_text("accel.rvv.vlen");
        swr = sw3dr::create(&olJobs, cfg);
        if (plat_setting("bench", 0)) swr->bench();
        LOG("Renderer : %s\n", "Hira-V sw3dr.lib (perspective-correct, depth, RVV, prepared and drawn over the harts)");
        support.texNPOT = true;
    }

    void deinit() {
        freeMips();
        delete[] swMips;
        delete[] frameNextTC;
        delete[] swSway;
        delete swr;
        swr = NULL;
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
        sw3dr::Target t = { swColor, swPitch, Core::width, Core::height };
        swr->begin(t);
        frameNextCount = 0;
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
        swr->clear(color, depth, clearColor);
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

// ---- a draw ------------------------------------------------------------------------
    void DIP(Mesh *mesh, const MeshRange &range) {
        if (offscreen || !swColor || range.iCount < 3) return;

        const Vertex *vb = mesh->vBuffer + range.vStart;
        const Index  *ib = mesh->iBuffer + range.iStart;

        // a face is FLAT (one palette colour, the game's untextured faces) where its
        // first vertex's colour.w is 142, face by face (OlStage::face); a draw with a
        // tile bound is TILE but for those
        sw3dr::State s;
        memset(&s, 0, sizeof(s));
        OlDraw r;
        memset(&r, 0, sizeof(r));
        const bool colored = vb[ib[0]].color.w == 142;
        Texture *tex = (Texture*)Core::active.textures[0];
        if (curTile) {
            r.mode    = M_TILE;
            s.texture = mipOf(curTile);
        } else if (colored) {
            r.mode    = M_FLAT;
        } else if (tex && tex->memory && !(tex->opt & OPT_PROXY)) {
            if (!tex->sw) {
                sw3dr::TextureDesc d = { uint16(tex->width), uint16(tex->height), sw3dr::RGBA8, sw3dr::BORROW, NULL };
                tex->sw = swr->texture(d, tex->memory);
            }
            r.mode    = M_RGBA;
            s.texture = tex->sw;
        } else {
            stats.dips[3]++;
            return;
        }
        stats.dips[r.mode]++;
        {
            // (measuring: the `dump` setting, N: frame N's draws, each a line)
            static int dumpAt = -1;
            if (dumpAt < 0) dumpAt = plat_setting("dump", 0);
            if (dumpAt && stats.frames + 1 == dumpAt) {
                char line[200];
                const Vertex &v0 = vb[ib[0]];
                const mat4 pm = mViewProj * mModel;
                snprintf(line, sizeof(line), "dip: mode %d tile %d blend %d shader %d pass %d tris %d colour %d,%d,%d,%d tc %d,%d depth %d%d cull %d w-row %.3g,%.3g,%.3g,%.3g",
                         r.mode, curTile ? 1 : 0, blendMode, shaderType, int(Core::pass), range.iCount / 3,
                         v0.color.x, v0.color.y, v0.color.z, v0.color.w, v0.texCoord.x, v0.texCoord.y,
                         depthTest ? 1 : 0, depthWrite ? 1 : 0, cullMode, pm.e30, pm.e31, pm.e32, pm.e33);
                plat_log(line);
            }
        }
        // the state: the room's palette (setPalette) -- a water room's colours tinted as
        // the GL path's (150, 230, 230 of 256); the blend, the render states, the scissor
        const bool water = swPalette == swPaletteWater && r.mode != M_RGBA;
        s.shade = r.mode == M_RGBA ? sw3dr::SHADE_COLOR : sw3dr::SHADE_LIGHT;
        s.stage = &olStage;
        s.tint[0] = water ? 150 : 256;
        s.tint[1] = s.tint[2] = water ? 230 : 256;
        r.tw = r.mode == M_RGBA ? uint16(tex->width)  : 256;
        r.th = r.mode == M_RGBA ? uint16(tex->height) : 256;
        switch (blendMode) {
            case RS_BLEND_ALPHA   : s.blend = sw3dr::BLEND_ALPHA;         break;
            case RS_BLEND_ADD     : s.blend = sw3dr::BLEND_ADD;           break;
            case RS_BLEND_MULT    : s.blend = sw3dr::BLEND_MULTIPLY;      break;
            case RS_BLEND_PREMULT : s.blend = sw3dr::BLEND_PREMULTIPLIED; break;
            default               : s.blend = sw3dr::BLEND_NONE;
        }
        s.flags = uint16((depthTest ? sw3dr::DEPTH_TEST : 0) | (depthWrite ? sw3dr::DEPTH_WRITE : 0) |
                         (alphaTest ? sw3dr::ALPHA_TEST : 0) | (colorWrite ? sw3dr::COLOR_WRITE : 0) | (water ? sw3dr::TINT : 0) |
                         (r.mode != M_RGBA ? sw3dr::FACE_HOOK : 0));
        // the trapezoid warp: room and model faces' alone (a sprite's texCoord.zw is its
        // corner's offset, not a warp)
        if (r.mode != M_RGBA && shaderType != 0 /* Shader::SPRITE: shader.h comes after this file */ &&
            (Core::pass == Core::passCompose || Core::pass == Core::passAmbient))
            s.flags |= sw3dr::WARP;
        s.cull = cullMode == RS_CULL_FRONT ? sw3dr::CULL_CCW : cullMode == RS_CULL_BACK ? sw3dr::CULL_CW : sw3dr::CULL_NONE;
        s.scissor[0] = swClipRect.x;  s.scissor[1] = swClipRect.y;  s.scissor[2] = swClipRect.z;  s.scissor[3] = swClipRect.w;
        // viewport x view-projection x model: clip space with x/w, y/w in pixels
        const short4 &vp = swViewport;
        mat4 m;
        m.viewport(float(vp.x), float(Core::height - vp.y), float(vp.z), -float(vp.w), 0.0f, 1.0f);
        m = m * mViewProj * mModel;
        s.m[0]  = m.e00;  s.m[1]  = m.e01;  s.m[2]  = m.e02;  s.m[3]  = m.e03;
        s.m[4]  = m.e10;  s.m[5]  = m.e11;  s.m[6]  = m.e12;  s.m[7]  = m.e13;
        s.m[8]  = m.e20;  s.m[9]  = m.e21;  s.m[10] = m.e22;  s.m[11] = m.e23;
        s.m[12] = m.e30;  s.m[13] = m.e31;  s.m[14] = m.e32;  s.m[15] = m.e33;
        const bool flatW = fabsf(m.e30) + fabsf(m.e31) + fabsf(m.e32) < 1e-6f * fabsf(m.e33);

        // the stage's: the light, the material
        r.colored  = colored || r.mode == M_TILE;     // its faces' colour.w to be looked at
        r.shading  = swShading;
        r.alphaMat = clamp(active.material.w, 0.0f, 1.0f);
        setupLighting(r.ls);
        r.soft = r.mode == M_TILE && (s.blend == sw3dr::BLEND_PREMULTIPLIED || s.blend == sw3dr::BLEND_ALPHA) && r.ls.type == 2;
        // a coloured fog is mixed per pixel (a black one is in the light)
        if (r.mode != M_RGBA && r.ls.fogDensity > 0.0f && !r.ls.fogBlack) {
            s.flags |= sw3dr::FOG;
            s.fog = r.ls.fogColor;
        }
        // the water's effects
        s.time = r.ls.time;
        frameUnderwater |= r.ls.uw;
        if (r.ls.uw && fxCausticsPixel) {
            s.fx |= sw3dr::FX_CAUSTICS;
            s.caustics = swCaustic;
        }
        if (r.soft && fxRipple) s.fx |= sw3dr::FX_RIPPLE;       // (the face hook keeps it on the surface's faces alone)
        if (fxWobble && (viewUnderwater || fxTest) && Core::pass == Core::passCompose && !flatW) {
            grow(swSway, swSwayCap, Core::height + 1);         // (made at endFrame: flush())
            s.fx |= sw3dr::FX_SWAY;
            s.sway = swSway;
            frameSway = true;
        }
        r.swim = fxWobble && !(viewUnderwater || fxTest) && r.ls.uw && !flatW && r.mode == M_TILE;
        if (r.swim) s.fx |= sw3dr::FX_SWIM;
        if (mesh->dynamic && animNextVB) {
            // an animated texture's faces: their next frame's coordinates, for the stage
            int lo = 65535, hi = 0;
            for (int i = 0; i < range.iCount; i++) {
                lo = min(lo, int(ib[i]));
                hi = max(hi, int(ib[i]));
            }
            const int n = hi - lo + 1;
            grow(frameNextTC, frameNextCap, frameNextCount + n);
            const ::Vertex *nv = animNextVB + range.vStart + lo;
            for (int i = 0; i < n; i++) frameNextTC[frameNextCount + i] = nv[i].texCoord;
            r.anim   = true;
            r.tcBase = frameNextCount - lo;
            frameNextCount += n;
            s.fx  |= sw3dr::FX_FADE;
            s.fade = uint8(clamp(animPhase, 0.0f, 1.0f) * 128.0f);
        }
        animNextVB = NULL;                // (handed over for this draw alone)
        s.user = &r;
        s.user_size = sizeof(r);

        sw3dr::Mesh sm;
        sm.vertices = vb;
        sm.indices  = mesh->iBuffer;
        sm.stride   = sizeof(Vertex);
        sm.dynamic  = mesh->dynamic;
        swr->draw(s, sm, uint32(range.iStart), uint32(range.iCount));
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
