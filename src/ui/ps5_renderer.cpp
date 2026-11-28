#include "ui/ps5_renderer.hpp"
#include "system/boot_log.hpp"

#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/clib.h>

#define STB_TRUETYPE_IMPLEMENTATION
#include "stb_truetype.h"
#include "stb_image.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace ps5 {

namespace {

constexpr float kPi = 3.14159265358979323846f;

struct Vertex2D {
    float x, y;
    float u, v;
    float r, g, b, a;
};

float clampf(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

float lerpf(float a, float b, float t) {
    return a + (b - a) * t;
}

Color lerpColor(Color a, Color b, float t) {
    return {
        lerpf(a.r, b.r, t),
        lerpf(a.g, b.g, t),
        lerpf(a.b, b.b, t),
        lerpf(a.a, b.a, t)
    };
}

// Decode next UTF-8 codepoint
uint32_t nextUtf8(const std::string& s, size_t& i) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    if (c < 0x80) {
        ++i;
        return c;
    }
    if ((c & 0xE0) == 0xC0 && i + 1 < s.size()) {
        uint32_t cp = ((c & 0x1F) << 6) | (static_cast<unsigned char>(s[i + 1]) & 0x3F);
        i += 2;
        return cp;
    }
    if ((c & 0xF0) == 0xE0 && i + 2 < s.size()) {
        uint32_t cp = ((c & 0x0F) << 12) |
                      ((static_cast<unsigned char>(s[i + 1]) & 0x3F) << 6) |
                      (static_cast<unsigned char>(s[i + 2]) & 0x3F);
        i += 3;
        return cp;
    }
    if ((c & 0xF8) == 0xF0 && i + 3 < s.size()) {
        uint32_t cp = ((c & 0x07) << 18) |
                      ((static_cast<unsigned char>(s[i + 1]) & 0x3F) << 12) |
                      ((static_cast<unsigned char>(s[i + 2]) & 0x3F) << 6) |
                      (static_cast<unsigned char>(s[i + 3]) & 0x3F);
        i += 4;
        return cp;
    }
    ++i;
    return '?';
}

uint32_t fnv1a(const std::string& str) {
    uint32_t h = 2166136261u;
    for (unsigned char c : str) {
        h ^= c;
        h *= 16777619u;
    }
    return h;
}

void drawUntexturedArrays(GLenum mode, const std::vector<Vertex2D>& verts) {
    if (verts.empty()) return;
    glDisable(GL_TEXTURE_2D);
    glEnableClientState(GL_VERTEX_ARRAY);
    glEnableClientState(GL_COLOR_ARRAY);
    glDisableClientState(GL_TEXTURE_COORD_ARRAY);

    glVertexPointer(2, GL_FLOAT, sizeof(Vertex2D), &verts[0].x);
    glColorPointer(4, GL_FLOAT, sizeof(Vertex2D), &verts[0].r);
    glDrawArrays(mode, 0, static_cast<GLsizei>(verts.size()));

    glDisableClientState(GL_COLOR_ARRAY);
    glDisableClientState(GL_VERTEX_ARRAY);
}

void drawTexturedArrays(GLenum mode, GLuint texId, const std::vector<Vertex2D>& verts) {
    if (verts.empty() || texId == 0) return;
    glEnable(GL_TEXTURE_2D);
    glBindTexture(GL_TEXTURE_2D, texId);

    glEnableClientState(GL_VERTEX_ARRAY);
    glEnableClientState(GL_TEXTURE_COORD_ARRAY);
    glEnableClientState(GL_COLOR_ARRAY);

    glVertexPointer(2, GL_FLOAT, sizeof(Vertex2D), &verts[0].x);
    glTexCoordPointer(2, GL_FLOAT, sizeof(Vertex2D), &verts[0].u);
    glColorPointer(4, GL_FLOAT, sizeof(Vertex2D), &verts[0].r);
    glDrawArrays(mode, 0, static_cast<GLsizei>(verts.size()));

    glDisableClientState(GL_COLOR_ARRAY);
    glDisableClientState(GL_TEXTURE_COORD_ARRAY);
    glDisableClientState(GL_VERTEX_ARRAY);
}

void buildRoundedPerimeter(float x, float y, float w, float h, float r,
                           std::vector<std::pair<float, float>>& pts, int cornerSegs = 10) {
    pts.clear();
    r = clampf(r, 0.0f, std::min(w, h) * 0.5f);
    if (r < 0.5f) {
        pts.push_back({x, y});
        pts.push_back({x + w, y});
        pts.push_back({x + w, y + h});
        pts.push_back({x, y + h});
        return;
    }

    const float corners[4][3] = {
        {x + w - r, y + r,     -kPi * 0.5f}, // top-right
        {x + w - r, y + h - r,  0.0f},       // bottom-right
        {x + r,     y + h - r,  kPi * 0.5f}, // bottom-left
        {x + r,     y + r,      kPi}         // top-left
    };

    pts.reserve(static_cast<size_t>(4 * (cornerSegs + 1)));
    for (int c = 0; c < 4; ++c) {
        const float cx = corners[c][0];
        const float cy = corners[c][1];
        const float startA = corners[c][2];
        for (int s = 0; s <= cornerSegs; ++s) {
            const float a = startA + (kPi * 0.5f) * (static_cast<float>(s) / static_cast<float>(cornerSegs));
            pts.push_back({cx + std::cos(a) * r, cy + std::sin(a) * r});
        }
    }
}

} // namespace

PS5Renderer::~PS5Renderer() {
    shutdown();
}

bool PS5Renderer::init() {
    if (initialized_) return true;

    BootLog::logf("PS5Renderer::init: configuring VitaGL (960x544, minimal 8MB threshold, MSAA=NONE)");
    vglUseTripleBuffering(GL_TRUE);
    vglWaitVblankStart(GL_TRUE);
    vglUseExtraMem(GL_TRUE);

    // Minimal, rock-solid VitaGL initialization on real PS Vita hardware.
    // Note: vglInitExtended returns GL_FALSE on direct 960x544 success and GL_TRUE only on fallback.
    const GLboolean resFallback = vglInitExtended(
        0,                  // Minimal default legacy draw pool
        static_cast<int>(SCREEN_W),
        static_cast<int>(SCREEN_H),
        8 * 1024 * 1024,    // 8 MB RAM threshold reserved for OS/networking
        SCE_GXM_MULTISAMPLE_NONE
    );
    BootLog::logf("vglInitExtended completed (fallback=%u) VRAM=%uMB/%uMB RAM=%uMB/%uMB",
                  static_cast<unsigned>(resFallback),
                  static_cast<unsigned>(vglMemFree(VGL_MEM_VRAM) / (1024 * 1024)),
                  static_cast<unsigned>(vglMemTotal(VGL_MEM_VRAM) / (1024 * 1024)),
                  static_cast<unsigned>(vglMemFree(VGL_MEM_RAM) / (1024 * 1024)),
                  static_cast<unsigned>(vglMemTotal(VGL_MEM_RAM) / (1024 * 1024)));

    glViewport(0, 0, static_cast<GLsizei>(SCREEN_W), static_cast<GLsizei>(SCREEN_H));
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glOrtho(0.0, SCREEN_W, SCREEN_H, 0.0, -1.0, 1.0);
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();

    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

    createRadialGlowTexture();
    loadBootSplashTexture();
    initParticles();

    // Load Inter TTF weights packaged into app0:assets/fonts/ (with safe embedded fallback if any missing)
    const bool fLight = loadFontFile(FontWeight::Light,   "app0:assets/fonts/Inter-Light.ttf");
    const bool fReg   = loadFontFile(FontWeight::Regular, "app0:assets/fonts/Inter-Regular.ttf");
    const bool fMed   = loadFontFile(FontWeight::Medium,  "app0:assets/fonts/Inter-Medium.ttf");
    const bool fBold  = loadFontFile(FontWeight::Bold,    "app0:assets/fonts/Inter-Bold.ttf");
    BootLog::logf("Fonts loaded: Light=%d Regular=%d Medium=%d Bold=%d",
                  fLight ? 1 : 0, fReg ? 1 : 0, fMed ? 1 : 0, fBold ? 1 : 0);

    // Pre-bake scaled (+20%) crisp 2x-oversampled UI sizes to eliminate first-frame hitches
    getOrBuildAtlas(FontWeight::Light, 20.0f);
    getOrBuildAtlas(FontWeight::Regular, 15.0f);
    getOrBuildAtlas(FontWeight::Regular, 17.0f);
    getOrBuildAtlas(FontWeight::Medium, 17.0f);
    getOrBuildAtlas(FontWeight::Medium, 20.0f);
    getOrBuildAtlas(FontWeight::Bold, 17.0f);
    getOrBuildAtlas(FontWeight::Bold, 20.0f);
    getOrBuildAtlas(FontWeight::Bold, 22.0f);
    getOrBuildAtlas(FontWeight::Bold, 24.0f);
    getOrBuildAtlas(FontWeight::Bold, 36.0f);
    getOrBuildAtlas(FontWeight::Bold, 40.0f);

    initialized_ = true;
    BootLog::logf("PS5Renderer::init: ready");
    return true;
}

void PS5Renderer::shutdown() {
    if (!initialized_) return;

    for (auto& kv : fontAtlases_) {
        if (kv.second.texId != 0) {
            glDeleteTextures(1, &kv.second.texId);
        }
    }
    fontAtlases_.clear();

    releaseBootSplashTexture();
    if (radialGlowTex_ != 0) {
        glDeleteTextures(1, &radialGlowTex_);
        radialGlowTex_ = 0;
    }

    glFinish();
    initialized_ = false;
}

bool PS5Renderer::loadFontFile(FontWeight weight, const char* path) {
    SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (fd < 0) {
        sceClibPrintf("[PS5Renderer] Cannot open font: %s (0x%08X)\n", path, fd);
        return false;
    }
    SceIoStat st{};
    if (sceIoGetstat(path, &st) < 0 || st.st_size <= 0) {
        sceIoClose(fd);
        return false;
    }
    auto& buf = fontData_[static_cast<int>(weight)];
    buf.resize(static_cast<size_t>(st.st_size));
    size_t readTotal = 0;
    while (readTotal < buf.size()) {
        int n = sceIoRead(fd, buf.data() + readTotal, buf.size() - readTotal);
        if (n <= 0) break;
        readTotal += static_cast<size_t>(n);
    }
    sceIoClose(fd);
    if (readTotal != buf.size()) {
        buf.clear();
        return false;
    }
    return true;
}

FontAtlas* PS5Renderer::getOrBuildFallbackAtlas(float pixelSize) {
    const int roundedPx = std::max(8, static_cast<int>(std::round(pixelSize)));
    const uint32_t key = (0xFFu << 16) | static_cast<uint32_t>(roundedPx);
    auto it = fontAtlases_.find(key);
    if (it != fontAtlases_.end()) return &it->second;

    // Minimal embedded 1x1 white block glyph fallback so text never crashes if TTFs are missing
    FontAtlas atlas;
    atlas.pixelSize = static_cast<float>(roundedPx);
    atlas.atlasW = 16;
    atlas.atlasH = 16;
    atlas.ascent = atlas.pixelSize * 0.8f;
    atlas.descent = -atlas.pixelSize * 0.2f;
    atlas.lineHeight = atlas.pixelSize * 1.15f;

    std::vector<uint8_t> rgba(16 * 16 * 4, 255);
    glGenTextures(1, &atlas.texId);
    glBindTexture(GL_TEXTURE_2D, atlas.texId);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());

    const float gw = atlas.pixelSize * 0.45f;
    const float gh = atlas.pixelSize * 0.62f;
    for (uint32_t cp = 0x20; cp <= 0xFF; ++cp) {
        GlyphInfo gi;
        if (cp == ' ') {
            gi.x0 = gi.x1 = gi.y0 = gi.y1 = 0.0f;
        } else {
            gi.x0 = 1.0f;
            gi.y0 = -gh;
            gi.x1 = gw;
            gi.y1 = 0.0f;
        }
        gi.u0 = 0.25f; gi.v0 = 0.25f; gi.u1 = 0.75f; gi.v1 = 0.75f;
        gi.xadvance = atlas.pixelSize * 0.56f;
        gi.valid = true;
        atlas.glyphs[cp] = gi;
    }

    auto res = fontAtlases_.emplace(key, std::move(atlas));
    return &res.first->second;
}

FontAtlas* PS5Renderer::getOrBuildAtlas(FontWeight weight, float pixelSize) {
    const int roundedPx = std::max(8, static_cast<int>(std::round(pixelSize)));
    int wIdx = static_cast<int>(weight);
    if (fontData_[wIdx].empty()) {
        // Fallback to any loaded weight, or built-in embedded fallback atlas
        wIdx = static_cast<int>(FontWeight::Regular);
        if (fontData_[wIdx].empty()) {
            for (int k = 0; k < 4; ++k) {
                if (!fontData_[k].empty()) { wIdx = k; break; }
            }
        }
        if (fontData_[wIdx].empty()) {
            return getOrBuildFallbackAtlas(pixelSize);
        }
    }

    const uint32_t key = (static_cast<uint32_t>(wIdx) << 16) | static_cast<uint32_t>(roundedPx);
    auto it = fontAtlases_.find(key);
    if (it != fontAtlases_.end()) return &it->second;

    stbtt_fontinfo info{};
    if (!stbtt_InitFont(&info, fontData_[wIdx].data(),
                        stbtt_GetFontOffsetForIndex(fontData_[wIdx].data(), 0))) {
        return getOrBuildFallbackAtlas(pixelSize);
    }

    // True 2x horizontal + vertical oversampling (oversample_h=2, oversample_v=2) for crystal-sharp VitaGL text
    const int oversample = (roundedPx <= 44) ? 2 : 1;
    const float bakePx = static_cast<float>(roundedPx * oversample);

    FontAtlas atlas;
    atlas.pixelSize = static_cast<float>(roundedPx);
    atlas.atlasW = 1024;
    atlas.atlasH = (bakePx >= 36.0f) ? 1024 : 512;

    const float scale = stbtt_ScaleForPixelHeight(&info, bakePx);
    const float invOversample = 1.0f / static_cast<float>(oversample);
    int asc = 0, desc = 0, lineGap = 0;
    stbtt_GetFontVMetrics(&info, &asc, &desc, &lineGap);
    atlas.ascent = asc * scale * invOversample;
    atlas.descent = desc * scale * invOversample;
    atlas.lineHeight = (asc - desc + lineGap) * scale * invOversample;

    std::vector<uint8_t> alphaBitmap(static_cast<size_t>(atlas.atlasW * atlas.atlasH), 0);

    // Codepoints: Printable ASCII + Latin-1 Spanish accents + UI symbols
    std::vector<uint32_t> codepoints;
    codepoints.reserve(240);
    for (uint32_t cp = 0x20; cp <= 0x7E; ++cp) codepoints.push_back(cp);
    for (uint32_t cp = 0xA0; cp <= 0xFF; ++cp) codepoints.push_back(cp);
    codepoints.push_back(0x2022); // •
    codepoints.push_back(0x2013); // –
    codepoints.push_back(0x2014); // —
    codepoints.push_back(0x2026); // …
    codepoints.push_back(0x2713); // ✓

    int penX = 2;
    int penY = 2;
    int rowH = 0;

    for (uint32_t cp : codepoints) {
        int glyphIdx = stbtt_FindGlyphIndex(&info, static_cast<int>(cp));
        if (glyphIdx == 0 && cp != ' ') continue;

        int adv = 0, lsb = 0;
        stbtt_GetGlyphHMetrics(&info, glyphIdx, &adv, &lsb);

        int ix0 = 0, iy0 = 0, ix1 = 0, iy1 = 0;
        stbtt_GetGlyphBitmapBox(&info, glyphIdx, scale, scale, &ix0, &iy0, &ix1, &iy1);
        const int gw = ix1 - ix0;
        const int gh = iy1 - iy0;

        if (penX + gw + 2 >= atlas.atlasW) {
            penX = 2;
            penY += rowH + 2;
            rowH = 0;
        }
        if (penY + gh + 2 >= atlas.atlasH) {
            break;
        }

        if (gw > 0 && gh > 0) {
            stbtt_MakeGlyphBitmap(&info,
                                  &alphaBitmap[static_cast<size_t>(penY * atlas.atlasW + penX)],
                                  gw, gh, atlas.atlasW, scale, scale, glyphIdx);
        }

        GlyphInfo gi;
        gi.x0 = static_cast<float>(ix0) * invOversample;
        gi.y0 = static_cast<float>(iy0) * invOversample;
        gi.x1 = static_cast<float>(ix1) * invOversample;
        gi.y1 = static_cast<float>(iy1) * invOversample;
        gi.u0 = static_cast<float>(penX) / static_cast<float>(atlas.atlasW);
        gi.v0 = static_cast<float>(penY) / static_cast<float>(atlas.atlasH);
        gi.u1 = static_cast<float>(penX + gw) / static_cast<float>(atlas.atlasW);
        gi.v1 = static_cast<float>(penY + gh) / static_cast<float>(atlas.atlasH);
        gi.xadvance = adv * scale * invOversample;
        gi.valid = true;
        atlas.glyphs[cp] = gi;

        penX += gw + 2;
        if (gh > rowH) rowH = gh;
    }

    // Upload as RGBA8 (white RGB + alpha mask) for clean tinting in VitaGL fixed-function pipeline
    std::vector<uint8_t> rgba(static_cast<size_t>(atlas.atlasW * atlas.atlasH * 4), 255);
    for (int i = 0; i < atlas.atlasW * atlas.atlasH; ++i) {
        rgba[static_cast<size_t>(i * 4 + 3)] = alphaBitmap[static_cast<size_t>(i)];
    }

    glGenTextures(1, &atlas.texId);
    glBindTexture(GL_TEXTURE_2D, atlas.texId);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, atlas.atlasW, atlas.atlasH, 0,
                 GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());

    auto res = fontAtlases_.emplace(key, std::move(atlas));
    return &res.first->second;
}

void PS5Renderer::createRadialGlowTexture() {
    constexpr int N = 128;
    std::vector<uint8_t> rgba(N * N * 4, 255);
    const float half = (N - 1) * 0.5f;
    for (int y = 0; y < N; ++y) {
        for (int x = 0; x < N; ++x) {
            const float dx = (x - half) / half;
            const float dy = (y - half) / half;
            const float d = std::sqrt(dx * dx + dy * dy);
            const float falloff = clampf(1.0f - d, 0.0f, 1.0f);
            const float smooth = falloff * falloff * (3.0f - 2.0f * falloff);
            const uint8_t a = static_cast<uint8_t>(clampf(smooth * smooth * 255.0f, 0.0f, 255.0f));
            rgba[static_cast<size_t>((y * N + x) * 4 + 3)] = a;
        }
    }
    glGenTextures(1, &radialGlowTex_);
    glBindTexture(GL_TEXTURE_2D, radialGlowTex_);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, N, N, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
}

void PS5Renderer::initParticles() {
    particles_.clear();
    particles_.resize(34);
    uint32_t rng = 0x5A17C0DEu;
    auto randf = [&rng]() -> float {
        rng = rng * 1664525u + 1013904223u;
        return static_cast<float>(rng & 0x00FFFFFFu) / static_cast<float>(0x01000000u);
    };

    for (size_t i = 0; i < particles_.size(); ++i) {
        auto& p = particles_[i];
        p.x = randf() * SCREEN_W;
        p.y = randf() * SCREEN_H;
        p.r = randf() * 2.1f + 0.7f;
        p.vx = (randf() - 0.35f) * 14.0f;
        p.vy = -randf() * 11.0f - 3.5f;
        p.gold = (i % 3 == 0);
        p.alpha = randf() * 0.42f + 0.14f;
    }
}

void PS5Renderer::updateParticles(float dt) {
    for (auto& p : particles_) {
        p.x += p.vx * dt;
        p.y += p.vy * dt;
        if (p.y < -10.0f) {
            p.y = SCREEN_H + 10.0f;
            p.x = std::fmod(p.x + 173.0f, SCREEN_W);
        }
        if (p.x > SCREEN_W + 10.0f) p.x = -10.0f;
        if (p.x < -10.0f) p.x = SCREEN_W + 10.0f;
    }
}

void PS5Renderer::setAmbientTarget(Color primary, Color secondary) {
    ambientTargetPrimary_ = primary;
    ambientTargetSecondary_ = secondary;
}

void PS5Renderer::beginFrame(float dtSeconds) {
    dtSeconds = clampf(dtSeconds, 0.001f, 0.05f);
    elapsedTime_ += dtSeconds;

    const float blend = clampf(dtSeconds * 5.0f, 0.0f, 1.0f);
    ambientPrimary_ = lerpColor(ambientPrimary_, ambientTargetPrimary_, blend);
    ambientSecondary_ = lerpColor(ambientSecondary_, ambientTargetSecondary_, blend);

    updateParticles(dtSeconds);

    glDisable(GL_SCISSOR_TEST);
    scissorStack_.clear();
    glClearColor(4.0f / 255.0f, 7.0f / 255.0f, 14.0f / 255.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
}

void PS5Renderer::endFrame(bool hasCommonDialog) {
    glDisable(GL_SCISSOR_TEST);
    vglSwapBuffers(hasCommonDialog ? GL_TRUE : GL_FALSE);
}

void PS5Renderer::drawPS5WaveRibbon(float alpha) {
    if (alpha <= 0.005f) return;

    // 3 sweeping translucent dark-silk PS5 Store wave ribbons rendered as GPU triangle strips
    struct WaveLayer {
        float yBase;
        float amp1;
        float amp2;
        float freq1;
        float freq2;
        float speed1;
        float speed2;
        float halfWidth;
        Color colCore;
        Color colEdge;
    };

    const WaveLayer layers[3] = {
        {210.0f, 44.0f, 22.0f, 0.0046f, 0.0095f, 0.28f, -0.19f, 118.0f,
         Color::rgba(28, 72, 148, 0.14f * alpha), Color::rgba(7, 10, 16, 0.0f)},
        {305.0f, 52.0f, 18.0f, 0.0038f, 0.0082f, -0.22f, 0.31f, 96.0f,
         Color::rgba(56, 145, 226, 0.11f * alpha), Color::rgba(7, 10, 16, 0.0f)},
        {392.0f, 36.0f, 26.0f, 0.0052f, 0.0074f, 0.18f, 0.25f, 82.0f,
         Color::rgba(147, 197, 253, 0.075f * alpha), Color::rgba(7, 10, 16, 0.0f)}
    };

    constexpr int kSegs = 40;
    std::vector<Vertex2D> topStrip;
    std::vector<Vertex2D> botStrip;
    std::vector<Vertex2D> ridgeStrip;
    topStrip.reserve((kSegs + 1) * 2);
    botStrip.reserve((kSegs + 1) * 2);
    ridgeStrip.reserve((kSegs + 1) * 2);

    const float t = elapsedTime_;
    for (int l = 0; l < 3; ++l) {
        const auto& wl = layers[l];
        topStrip.clear();
        botStrip.clear();
        ridgeStrip.clear();

        for (int i = 0; i <= kSegs; ++i) {
            const float u = static_cast<float>(i) / static_cast<float>(kSegs);
            const float x = -20.0f + u * (SCREEN_W + 40.0f);
            const float yMid = wl.yBase
                             + std::sin(x * wl.freq1 + t * wl.speed1 + l * 1.4f) * wl.amp1
                             + std::cos(x * wl.freq2 + t * wl.speed2 - l * 0.9f) * wl.amp2
                             - (u - 0.5f) * 65.0f;
            const float wVar = wl.halfWidth * (0.78f + 0.32f * std::sin(u * kPi + t * 0.17f + l));
            const float edgeFade = std::sin(u * kPi);
            const float coreA = wl.colCore.a * (0.55f + 0.45f * edgeFade);

            topStrip.push_back({x, yMid - wVar, 0, 0, wl.colEdge.r, wl.colEdge.g, wl.colEdge.b, 0.0f});
            topStrip.push_back({x, yMid,        0, 0, wl.colCore.r, wl.colCore.g, wl.colCore.b, coreA});

            botStrip.push_back({x, yMid,        0, 0, wl.colCore.r, wl.colCore.g, wl.colCore.b, coreA});
            botStrip.push_back({x, yMid + wVar, 0, 0, wl.colEdge.r, wl.colEdge.g, wl.colEdge.b, 0.0f});

            // Thin crisp silk highlight crest along the center of each ribbon
            const float crestA = coreA * 0.72f;
            ridgeStrip.push_back({x, yMid - 1.4f, 0, 0, 0.80f, 0.90f, 1.0f, crestA});
            ridgeStrip.push_back({x, yMid + 1.4f, 0, 0, 0.80f, 0.90f, 1.0f, 0.0f});
        }
        drawUntexturedArrays(GL_TRIANGLE_STRIP, topStrip);
        drawUntexturedArrays(GL_TRIANGLE_STRIP, botStrip);
        drawUntexturedArrays(GL_TRIANGLE_STRIP, ridgeStrip);
    }
}

void PS5Renderer::drawBaseBackground() {
    // Deep PS5 Store obsidian canvas (#070a10 -> #050810 -> #03050a)
    drawGradientRect4(
        0.0f, 0.0f, SCREEN_W, SCREEN_H,
        Color::hex(0x0a101d), Color::hex(0x070a10),
        Color::hex(0x03050a), Color::hex(0x070a10)
    );
    // Signature PS5 translucent dark silk wave ribbons
    drawPS5WaveRibbon(1.0f);
    // Ambient PS5 radial glow from focused cover art
    drawAmbientGlow(710.0f, 155.0f, 460.0f, ambientPrimary_, 0.48f);
    drawAmbientGlow(240.0f, 440.0f, 360.0f, ambientSecondary_, 0.24f);
}

void PS5Renderer::drawAmbientGlow(float cx, float cy, float radius, Color color, float intensity) {
    if (radialGlowTex_ == 0 || intensity <= 0.001f) return;
    Color c = color;
    c.a = clampf(intensity, 0.0f, 1.0f);
    drawImage(radialGlowTex_, cx - radius, cy - radius, radius * 2.0f, radius * 2.0f, c);
}

void PS5Renderer::drawParticles() {
    for (const auto& p : particles_) {
        Color col = p.gold
            ? Color::rgba(253, 224, 150, p.alpha)
            : Color::rgba(147, 197, 253, p.alpha);
        // Soft bokeh halo + bright core
        drawAmbientGlow(p.x, p.y, p.r * 3.8f, col, p.alpha * 0.45f);
        drawCircle(p.x, p.y, p.r, col, 12);
    }
}

void PS5Renderer::drawHeroScrim() {
    // Replicates ui_reference.html cinematic hero gradient mask
    // Horizontal: 0% 0.94 -> 45% 0.62 -> 100% 0.12
    const Color bg = Color::hex(0x04070e);
    drawGradientRectH(0.0f, 0.0f, SCREEN_W * 0.45f, 345.0f, bg.withAlpha(0.95f), bg.withAlpha(0.62f));
    drawGradientRectH(SCREEN_W * 0.45f, 0.0f, SCREEN_W * 0.55f, 345.0f, bg.withAlpha(0.62f), bg.withAlpha(0.12f));

    // Vertical: top shade -> clear middle -> deep obsidian at bottom of hero
    drawGradientRectV(0.0f, 0.0f, SCREEN_W, 130.0f, bg.withAlpha(0.68f), bg.withAlpha(0.04f));
    drawGradientRectV(0.0f, 190.0f, SCREEN_W, 130.0f, bg.withAlpha(0.05f), bg.withAlpha(0.94f));
    drawGradientRectV(0.0f, 320.0f, SCREEN_W, 65.0f,  bg.withAlpha(0.94f), bg.withAlpha(1.0f));
    drawRect(0.0f, 385.0f, SCREEN_W, SCREEN_H - 385.0f, bg.withAlpha(0.96f));
}

void PS5Renderer::drawHubScrim() {
    // Replicates ui_reference.html Game Hub full-screen mask
    const Color bg = Color::hex(0x04070e);
    drawGradientRectH(0.0f, 0.0f, SCREEN_W * 0.52f, SCREEN_H, bg.withAlpha(0.96f), bg.withAlpha(0.56f));
    drawGradientRectH(SCREEN_W * 0.52f, 0.0f, SCREEN_W * 0.48f, SCREEN_H, bg.withAlpha(0.56f), bg.withAlpha(0.12f));
    drawGradientRectV(0.0f, 0.0f, SCREEN_W, 160.0f, bg.withAlpha(0.48f), bg.withAlpha(0.06f));
    drawGradientRectV(0.0f, 240.0f, SCREEN_W, 190.0f, bg.withAlpha(0.08f), bg.withAlpha(0.94f));
    drawRect(0.0f, 430.0f, SCREEN_W, SCREEN_H - 430.0f, bg.withAlpha(0.98f));
}

void PS5Renderer::pushScissor(float x, float y, float w, float h) {
    int sx = static_cast<int>(std::floor(x));
    int sy = static_cast<int>(std::floor(SCREEN_H - (y + h)));
    int sw = static_cast<int>(std::ceil(w));
    int sh = static_cast<int>(std::ceil(h));
    if (sx < 0) { sw += sx; sx = 0; }
    if (sy < 0) { sh += sy; sy = 0; }
    if (sw < 0) sw = 0;
    if (sh < 0) sh = 0;

    // Strictly intersect with active parent scissor so nested card clips never escape their scroll viewport
    if (!scissorStack_.empty()) {
        const ScissorRect& p = scissorStack_.back();
        const int x0 = std::max(sx, p.x);
        const int y0 = std::max(sy, p.y);
        const int x1 = std::min(sx + sw, p.x + p.w);
        const int y1 = std::min(sy + sh, p.y + p.h);
        sx = x0;
        sy = y0;
        sw = std::max(0, x1 - x0);
        sh = std::max(0, y1 - y0);
    }

    scissorStack_.push_back({sx, sy, sw, sh});
    glEnable(GL_SCISSOR_TEST);
    glScissor(sx, sy, sw, sh);
}

void PS5Renderer::popScissor() {
    if (!scissorStack_.empty()) scissorStack_.pop_back();
    if (scissorStack_.empty()) {
        glDisable(GL_SCISSOR_TEST);
    } else {
        const auto& r = scissorStack_.back();
        glEnable(GL_SCISSOR_TEST);
        glScissor(r.x, r.y, r.w, r.h);
    }
}

void PS5Renderer::drawRect(float x, float y, float w, float h, Color c) {
    drawGradientRect4(x, y, w, h, c, c, c, c);
}

void PS5Renderer::drawGradientRectV(float x, float y, float w, float h, Color top, Color bottom) {
    drawGradientRect4(x, y, w, h, top, top, bottom, bottom);
}

void PS5Renderer::drawGradientRectH(float x, float y, float w, float h, Color left, Color right) {
    drawGradientRect4(x, y, w, h, left, right, right, left);
}

void PS5Renderer::drawGradientRect4(float x, float y, float w, float h,
                                    Color tl, Color tr, Color br, Color bl) {
    std::vector<Vertex2D> v = {
        {x,     y,     0, 0, tl.r, tl.g, tl.b, tl.a},
        {x + w, y,     0, 0, tr.r, tr.g, tr.b, tr.a},
        {x,     y + h, 0, 0, bl.r, bl.g, bl.b, bl.a},
        {x + w, y + h, 0, 0, br.r, br.g, br.b, br.a}
    };
    drawUntexturedArrays(GL_TRIANGLE_STRIP, v);
}

void PS5Renderer::drawRoundedRect(float x, float y, float w, float h, float radius, Color c) {
    if (w <= 0.0f || h <= 0.0f || c.a <= 0.001f) return;
    std::vector<std::pair<float, float>> pts;
    buildRoundedPerimeter(x, y, w, h, radius, pts, 10);

    std::vector<Vertex2D> v;
    v.reserve(pts.size() + 2);
    v.push_back({x + w * 0.5f, y + h * 0.5f, 0, 0, c.r, c.g, c.b, c.a});
    for (const auto& p : pts) {
        v.push_back({p.first, p.second, 0, 0, c.r, c.g, c.b, c.a});
    }
    v.push_back({pts[0].first, pts[0].second, 0, 0, c.r, c.g, c.b, c.a});
    drawUntexturedArrays(GL_TRIANGLE_FAN, v);
}

void PS5Renderer::drawRoundedRectGradientH(float x, float y, float w, float h, float radius,
                                           Color left, Color right) {
    if (w <= 0.0f || h <= 0.0f) return;
    std::vector<std::pair<float, float>> pts;
    buildRoundedPerimeter(x, y, w, h, radius, pts, 10);

    Color mid = lerpColor(left, right, 0.5f);
    std::vector<Vertex2D> v;
    v.reserve(pts.size() + 2);
    v.push_back({x + w * 0.5f, y + h * 0.5f, 0, 0, mid.r, mid.g, mid.b, mid.a});
    for (const auto& p : pts) {
        float t = clampf((p.first - x) / w, 0.0f, 1.0f);
        Color pc = lerpColor(left, right, t);
        v.push_back({p.first, p.second, 0, 0, pc.r, pc.g, pc.b, pc.a});
    }
    {
        float t = clampf((pts[0].first - x) / w, 0.0f, 1.0f);
        Color pc = lerpColor(left, right, t);
        v.push_back({pts[0].first, pts[0].second, 0, 0, pc.r, pc.g, pc.b, pc.a});
    }
    drawUntexturedArrays(GL_TRIANGLE_FAN, v);
}

void PS5Renderer::drawRoundedRectOutline(float x, float y, float w, float h, float radius,
                                         float thickness, Color c) {
    if (w <= 0.0f || h <= 0.0f || thickness <= 0.0f || c.a <= 0.001f) return;

    std::vector<std::pair<float, float>> outerPts;
    std::vector<std::pair<float, float>> innerPts;
    buildRoundedPerimeter(x, y, w, h, radius, outerPts, 10);
    buildRoundedPerimeter(x + thickness, y + thickness,
                          std::max(1.0f, w - thickness * 2.0f),
                          std::max(1.0f, h - thickness * 2.0f),
                          std::max(0.0f, radius - thickness), innerPts, 10);

    const size_t n = std::min(outerPts.size(), innerPts.size());
    std::vector<Vertex2D> v;
    v.reserve((n + 1) * 2);
    for (size_t i = 0; i <= n; ++i) {
        const size_t idx = i % n;
        v.push_back({outerPts[idx].first, outerPts[idx].second, 0, 0, c.r, c.g, c.b, c.a});
        v.push_back({innerPts[idx].first, innerPts[idx].second, 0, 0, c.r, c.g, c.b, c.a});
    }
    drawUntexturedArrays(GL_TRIANGLE_STRIP, v);
}

void PS5Renderer::drawCircle(float cx, float cy, float radius, Color c, int segments) {
    if (radius <= 0.0f || c.a <= 0.001f) return;
    std::vector<Vertex2D> v;
    v.reserve(static_cast<size_t>(segments + 2));
    v.push_back({cx, cy, 0, 0, c.r, c.g, c.b, c.a});
    for (int i = 0; i <= segments; ++i) {
        const float a = (static_cast<float>(i) / static_cast<float>(segments)) * 2.0f * kPi;
        v.push_back({cx + std::cos(a) * radius, cy + std::sin(a) * radius, 0, 0, c.r, c.g, c.b, c.a});
    }
    drawUntexturedArrays(GL_TRIANGLE_FAN, v);
}

void PS5Renderer::drawCircleOutline(float cx, float cy, float radius, float thickness,
                                    Color c, int segments) {
    drawArc(cx, cy, radius, thickness, 0.0f, 2.0f * kPi, c, segments);
}

void PS5Renderer::drawArc(float cx, float cy, float radius, float thickness,
                          float startAngleRad, float endAngleRad, Color c, int segments) {
    if (radius <= 0.0f || thickness <= 0.0f || c.a <= 0.001f) return;
    const float rOuter = radius + thickness * 0.5f;
    const float rInner = std::max(0.0f, radius - thickness * 0.5f);
    std::vector<Vertex2D> v;
    v.reserve(static_cast<size_t>((segments + 1) * 2));
    for (int i = 0; i <= segments; ++i) {
        const float t = static_cast<float>(i) / static_cast<float>(segments);
        const float a = startAngleRad + (endAngleRad - startAngleRad) * t;
        const float ca = std::cos(a);
        const float sa = std::sin(a);
        v.push_back({cx + ca * rOuter, cy + sa * rOuter, 0, 0, c.r, c.g, c.b, c.a});
        v.push_back({cx + ca * rInner, cy + sa * rInner, 0, 0, c.r, c.g, c.b, c.a});
    }
    drawUntexturedArrays(GL_TRIANGLE_STRIP, v);
}

void PS5Renderer::drawLine(float x0, float y0, float x1, float y1, float thickness, Color c) {
    const float dx = x1 - x0;
    const float dy = y1 - y0;
    const float len = std::sqrt(dx * dx + dy * dy);
    if (len < 0.001f) return;
    const float nx = (-dy / len) * (thickness * 0.5f);
    const float ny = (dx / len) * (thickness * 0.5f);

    std::vector<Vertex2D> v = {
        {x0 + nx, y0 + ny, 0, 0, c.r, c.g, c.b, c.a},
        {x0 - nx, y0 - ny, 0, 0, c.r, c.g, c.b, c.a},
        {x1 + nx, y1 + ny, 0, 0, c.r, c.g, c.b, c.a},
        {x1 - nx, y1 - ny, 0, 0, c.r, c.g, c.b, c.a}
    };
    drawUntexturedArrays(GL_TRIANGLE_STRIP, v);
}

void PS5Renderer::drawImage(GLuint texId, float x, float y, float w, float h,
                            Color tint, float u0, float v0, float u1, float v1) {
    if (texId == 0) return;
    std::vector<Vertex2D> v = {
        {x,     y,     u0, v0, tint.r, tint.g, tint.b, tint.a},
        {x + w, y,     u1, v0, tint.r, tint.g, tint.b, tint.a},
        {x,     y + h, u0, v1, tint.r, tint.g, tint.b, tint.a},
        {x + w, y + h, u1, v1, tint.r, tint.g, tint.b, tint.a}
    };
    drawTexturedArrays(GL_TRIANGLE_STRIP, texId, v);
}

void PS5Renderer::drawRoundedImage(GLuint texId, float x, float y, float w, float h, float radius,
                                   Color tint, float u0, float v0, float u1, float v1) {
    if (texId == 0 || w <= 0.0f || h <= 0.0f) return;
    std::vector<std::pair<float, float>> pts;
    buildRoundedPerimeter(x, y, w, h, radius, pts, 10);

    std::vector<Vertex2D> v;
    v.reserve(pts.size() + 2);
    v.push_back({x + w * 0.5f, y + h * 0.5f, (u0 + u1) * 0.5f, (v0 + v1) * 0.5f,
                 tint.r, tint.g, tint.b, tint.a});
    for (const auto& p : pts) {
        const float tx = (p.first - x) / w;
        const float ty = (p.second - y) / h;
        v.push_back({p.first, p.second, lerpf(u0, u1, tx), lerpf(v0, v1, ty),
                     tint.r, tint.g, tint.b, tint.a});
    }
    {
        const float tx = (pts[0].first - x) / w;
        const float ty = (pts[0].second - y) / h;
        v.push_back({pts[0].first, pts[0].second, lerpf(u0, u1, tx), lerpf(v0, v1, ty),
                     tint.r, tint.g, tint.b, tint.a});
    }
    drawTexturedArrays(GL_TRIANGLE_FAN, texId, v);
}

void PS5Renderer::drawBlurredCoverBackdrop(GLuint texId, float x, float y, float w, float h,
                                           Color fallbackPrimary, Color fallbackSecondary,
                                           float alpha, float kenBurnsProgress) {
    // Rich ambient base gradient
    drawGradientRect4(
        x, y, w, h,
        fallbackSecondary.withAlpha(alpha), fallbackPrimary.withAlpha(alpha * 0.9f),
        Color::hex(0x070a10, alpha), Color::hex(0x070a10, alpha)
    );
    const float kb = clampf(kenBurnsProgress, 0.0f, 1.0f);
    const float glowDriftX = (kb - 0.5f) * 34.0f;
    drawAmbientGlow(x + w * 0.74f + glowDriftX, y + h * 0.36f, w * 0.45f, fallbackPrimary, 0.75f * alpha);

    if (texId != 0) {
        // Multi-tap offset blend + gentle slow Ken Burns zoom (1.00x -> 1.06x) and pan
        const float zoom = 1.0f + 0.06f * kb;
        const float panX = (kb - 0.5f) * 28.0f;
        const float zoomW = w * 0.70f * zoom;
        const float zoomH = zoomW;
        const float bx = x + w - zoomW * 0.88f + panX;
        const float by = y - (zoomH - h) * 0.38f;

        pushScissor(x, y, w, h);
        static const float kOffsets[5][3] = {
            { 0.0f,  0.0f, 0.36f},
            {-9.0f, -6.0f, 0.16f},
            { 9.0f, -6.0f, 0.16f},
            {-9.0f,  6.0f, 0.16f},
            { 9.0f,  6.0f, 0.16f}
        };
        for (int i = 0; i < 5; ++i) {
            drawImage(texId, bx + kOffsets[i][0], by + kOffsets[i][1], zoomW, zoomH,
                      {0.92f, 0.94f, 1.0f, kOffsets[i][2] * alpha});
        }
        popScissor();
    }
}

void PS5Renderer::drawKenBurnsBackdrop(GLuint texId, float x, float y, float w, float h,
                                       float progress01, int dirSign, float alpha) {
    if (texId == 0 || alpha <= 0.005f) return;
    const float p = clampf(progress01, 0.0f, 1.0f);
    // Smooth Ken Burns slow zoom (1.00x -> 1.08x) + subtle alternating horizontal pan
    const float zoom = 1.0f + 0.08f * p;
    const float drawW = w * zoom;
    const float drawH = h * zoom;
    const float maxPanX = (drawW - w) * 0.45f;
    const float panOffset = (dirSign >= 0 ? 1.0f : -1.0f) * (p - 0.5f) * 2.0f * maxPanX;
    const float dx = x - (drawW - w) * 0.5f + panOffset;
    const float dy = y - (drawH - h) * 0.5f;

    pushScissor(x, y, w, h);
    drawImage(texId, dx, dy, drawW, drawH, {1.0f, 1.0f, 1.0f, alpha});
    popScissor();
}

void PS5Renderer::drawProceduralCover(float x, float y, float w, float h, float radius,
                                      Color c1, Color c2, Color c3, uint32_t seed, float brightness) {
    Color b1 = {c1.r * brightness, c1.g * brightness, c1.b * brightness, 1.0f};
    Color b2 = {c2.r * brightness, c2.g * brightness, c2.b * brightness, 1.0f};
    Color b3 = {c3.r * brightness, c3.g * brightness, c3.b * brightness, 1.0f};

    drawRoundedRect(x, y, w, h, radius, b2);

    pushScissor(x, y, w, h);
    drawAmbientGlow(x + w * 0.32f, y + h * 0.28f, w * 0.85f, b1, 0.92f);
    drawAmbientGlow(x + w * 0.82f, y + h * 0.82f, w * 0.62f, b3, 0.48f);

    // Clean minimalist PlayStation Store geometric emblem (no text inside the tile!)
    const float cx = x + w * 0.5f;
    const float cy = y + h * 0.5f;
    const float r = w * 0.28f;
    const uint32_t style = seed % 4;
    if (style == 0) {
        drawCircleOutline(cx, cy, r * 1.15f, 2.2f, b3.withAlpha(0.75f), 28);
        drawCircle(cx, cy, r * 0.62f, b3.withAlpha(0.24f), 24);
        drawCircleOutline(cx, cy, r * 0.62f, 2.2f, Color::hex(0xffffff, 0.88f * brightness), 24);
    } else if (style == 1) {
        drawRoundedRect(cx - r, cy - r, r * 2.0f, r * 2.0f, r * 0.42f, b3.withAlpha(0.20f));
        drawRoundedRectOutline(cx - r, cy - r, r * 2.0f, r * 2.0f, r * 0.42f, 2.4f,
                               Color::hex(0xffffff, 0.88f * brightness));
        drawCircle(cx, cy, r * 0.30f, b3.withAlpha(0.9f), 18);
    } else if (style == 2) {
        drawCircle(cx, cy, r * 0.95f, b3.withAlpha(0.18f), 28);
        drawLine(cx - r * 0.7f, cy + r * 0.5f, cx, cy - r * 0.65f, 3.0f, Color::hex(0xffffff, 0.9f * brightness));
        drawLine(cx, cy - r * 0.65f, cx + r * 0.7f, cy + r * 0.5f, 3.0f, Color::hex(0xffffff, 0.9f * brightness));
        drawLine(cx - r * 0.7f, cy + r * 0.5f, cx + r * 0.7f, cy + r * 0.5f, 2.4f, b3.withAlpha(0.85f));
    } else {
        drawCircleOutline(cx, cy, r * 1.0f, 3.2f, b3.withAlpha(0.85f), 28);
        drawCircleOutline(cx, cy, r * 0.58f, 2.2f, Color::hex(0xffffff, 0.9f * brightness), 24);
    }
    popScissor();
}

void PS5Renderer::drawPS5FocusRing(float x, float y, float w, float h, float radius, float pulsePhase) {
    // Breathing sine curve (2.4s period matching ui_reference.html ps5FocusPulse)
    const float pulse = 0.5f + 0.5f * std::sin(pulsePhase * (2.0f * kPi / 2.4f));

    // Soft multi-layer white outer glow
    const float glowAlphaBase = 0.10f + 0.08f * pulse;
    for (int layer = 3; layer >= 1; --layer) {
        const float expand = 5.0f + layer * (3.2f + 1.4f * pulse);
        const float alpha = glowAlphaBase / static_cast<float>(layer);
        drawRoundedRectOutline(
            x - expand, y - expand, w + expand * 2.0f, h + expand * 2.0f,
            radius + expand, 3.0f, Color::hex(0xffffff, alpha)
        );
    }

    // 2.5px pure obsidian inner gap (#04070e)
    drawRoundedRectOutline(
        x - 2.5f, y - 2.5f, w + 5.0f, h + 5.0f,
        radius + 2.5f, 2.5f, Color::hex(0x04070e, 0.98f)
    );

    // 2.5px pure white PS5 focus border (#ffffff)
    drawRoundedRectOutline(
        x - 5.0f, y - 5.0f, w + 10.0f, h + 10.0f,
        radius + 5.0f, 2.5f, Color::hex(0xffffff, 1.0f)
    );
}

void PS5Renderer::drawPS5DoubleFocusRing(float x, float y, float w, float h, float radius, float pulsePhase) {
    const float pulse = 0.5f + 0.5f * std::sin(pulsePhase * (2.0f * kPi / 2.2f));

    // Soft PS5 outer halo
    for (int layer = 2; layer >= 1; --layer) {
        const float expand = 5.5f + layer * (3.0f + 1.2f * pulse);
        drawRoundedRectOutline(
            x - expand, y - expand, w + expand * 2.0f, h + expand * 2.0f,
            radius + expand, 2.6f, Color::hex(0xffffff, (0.09f + 0.06f * pulse) / static_cast<float>(layer))
        );
    }

    // Inner hairline bright border hugging the card
    drawRoundedRectOutline(
        x - 1.2f, y - 1.2f, w + 2.4f, h + 2.4f,
        radius + 1.2f, 1.2f, Color::hex(0xffffff, 0.82f)
    );
    // Dark obsidian separator channel
    drawRoundedRectOutline(
        x - 3.4f, y - 3.4f, w + 6.8f, h + 6.8f,
        radius + 3.4f, 2.2f, Color::hex(0x070a10, 0.96f)
    );
    // Outer pure white signature PS5 focus ring
    drawRoundedRectOutline(
        x - 5.4f, y - 5.4f, w + 10.8f, h + 10.8f,
        radius + 5.4f, 2.0f, Color::hex(0xffffff, 1.0f)
    );
}

void PS5Renderer::drawPS5PillFocusRing(float x, float y, float w, float h, float pulsePhase) {
    drawPS5FocusRing(x, y, w, h, h * 0.5f, pulsePhase);
}

void PS5Renderer::drawVitaHubEmblem(float cx, float cy, float size, Color color) {
    // Minimalist geometric PS Vita Hub emblem: rounded console pill + subtle dots + sleek V chevron
    const float w = size * 1.50f;
    const float h = size * 0.78f;
    const float x = cx - w * 0.5f;
    const float y = cy - h * 0.5f;
    const float stroke = std::max(2.2f, size * 0.075f);

    drawRoundedRectOutline(x, y, w, h, h * 0.48f, stroke, color);
    const float dotR = std::max(2.0f, size * 0.062f);
    drawCircle(cx - w * 0.31f, cy, dotR, color, 16);
    drawCircle(cx + w * 0.31f, cy, dotR, color, 16);

    // Center V chevron
    const float vw = size * 0.22f;
    const float vh = size * 0.21f;
    const float vStroke = std::max(2.4f, size * 0.088f);
    drawLine(cx - vw, cy - vh * 0.70f, cx, cy + vh * 0.85f, vStroke, color);
    drawLine(cx, cy + vh * 0.85f, cx + vw, cy - vh * 0.70f, vStroke, color);
}

void PS5Renderer::loadBootSplashTexture() {
    if (bootSplashTex_ != 0) return;
    const char* path = "app0:assets/splash_psvitahub.png";
    SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (fd < 0) return;
    SceIoStat st{};
    if (sceIoGetstat(path, &st) < 0 || st.st_size <= 64 || st.st_size > 2 * 1024 * 1024) {
        sceIoClose(fd);
        return;
    }
    std::vector<uint8_t> raw(static_cast<size_t>(st.st_size));
    size_t got = 0;
    while (got < raw.size()) {
        int n = sceIoRead(fd, raw.data() + got, static_cast<SceSize>(raw.size() - got));
        if (n <= 0) break;
        got += static_cast<size_t>(n);
    }
    sceIoClose(fd);
    if (got != raw.size()) return;

    int w = 0, h = 0, comp = 0;
    stbi_uc* pixels = stbi_load_from_memory(raw.data(), static_cast<int>(raw.size()), &w, &h, &comp, 4);
    if (!pixels || w <= 0 || h <= 0) {
        if (pixels) stbi_image_free(pixels);
        return;
    }

    glGenTextures(1, &bootSplashTex_);
    glBindTexture(GL_TEXTURE_2D, bootSplashTex_);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    stbi_image_free(pixels);
    BootLog::logf("Loaded custom PS Vita Hub boot splash (%dx%d, tex=%u)", w, h, static_cast<unsigned>(bootSplashTex_));
}

void PS5Renderer::releaseBootSplashTexture() {
    if (bootSplashTex_ != 0) {
        glDeleteTextures(1, &bootSplashTex_);
        bootSplashTex_ = 0;
    }
}

void PS5Renderer::drawBootSplash(float progress01, const std::string& statusText, float alpha) {
    if (alpha <= 0.005f) return;

    const float cx = SCREEN_W * 0.5f;
    float barY = 324.0f;

    if (bootSplashTex_ != 0) {
        // Native 960x544 branded PS Vita Hub splash image from Frame 0 (zero VitaGL logo!)
        drawImage(bootSplashTex_, 0.0f, 0.0f, SCREEN_W, SCREEN_H, {1.0f, 1.0f, 1.0f, alpha});
        barY = 414.0f;
    } else {
        // Procedural fallback if image is ever absent
        drawGradientRect4(
            0.0f, 0.0f, SCREEN_W, SCREEN_H,
            Color::hex(0x0a101d, alpha), Color::hex(0x070a10, alpha),
            Color::hex(0x03050a, alpha), Color::hex(0x070a10, alpha)
        );
        drawPS5WaveRibbon(alpha * 1.15f);
        const float pulse = 0.5f + 0.5f * std::sin(elapsedTime_ * 2.6f);
        drawAmbientGlow(SCREEN_W * 0.5f, SCREEN_H * 0.42f, 320.0f + pulse * 30.0f,
                        Color::hex(0x0070d1), (0.34f + pulse * 0.08f) * alpha);
        drawVitaHubEmblem(cx, 198.0f, 64.0f, Color::hex(0xffffff, alpha));
        drawText("PS Vita Hub", cx, 252.0f, FontWeight::Bold, 40.0f, Color::hex(0xffffff, alpha), 0.5f);
    }

    // Sleek PlayStation Blue loading progress bar
    const float barW = 296.0f;
    const float barH = 5.0f;
    const float barX = cx - barW * 0.5f;
    drawRoundedRect(barX, barY, barW, barH, 2.5f, Color::hex(0xffffff, 0.16f * alpha));
    const float fillW = barW * clampf(progress01, 0.05f, 1.0f);
    drawRoundedRectGradientH(barX, barY, fillW, barH, 2.5f,
                             Color::hex(0x0070d1, alpha), Color::hex(0x7dd3fc, alpha));

    drawText(statusText, cx, barY + 18.0f, FontWeight::Regular, 15.0f, Color::hex(0xcbd5e1, alpha), 0.5f);
}

void PS5Renderer::drawPSStoreBagIcon(float x, float y, float size, Color color) {
    x = std::floor(x);
    y = std::floor(y);
    const float bx = std::floor(x + size * 0.14f);
    const float by = std::floor(y + size * 0.28f);
    const float bw = std::floor(size * 0.72f);
    const float bh = std::floor(size * 0.64f);
    drawRoundedRect(bx, by, bw, bh, size * 0.11f, color);
    // Top handle arc
    drawArc(std::floor(x + size * 0.50f), std::floor(by + size * 0.02f), size * 0.18f, size * 0.09f,
            kPi, 2.0f * kPi, color, 16);
    // Inner PlayStation smile curve
    drawArc(std::floor(x + size * 0.50f), std::floor(by + bh * 0.28f), size * 0.16f, size * 0.085f,
            0.12f * kPi, 0.88f * kPi, Color::hex(0x04070e, 0.95f), 14);
}

void PS5Renderer::drawSearchIcon(float cx, float cy, float size, Color color) {
    cx = std::floor(cx);
    cy = std::floor(cy);
    const float r = size * 0.30f;
    const float ox = std::floor(cx - size * 0.08f);
    const float oy = std::floor(cy - size * 0.08f);
    drawCircleOutline(ox, oy, r, 1.9f, color, 20);
    drawLine(ox + r * 0.72f, oy + r * 0.72f, cx + size * 0.36f, cy + size * 0.36f, 2.1f, color);
}

void PS5Renderer::drawDownloadIcon(float cx, float cy, float size, Color color) {
    cx = std::floor(cx);
    cy = std::floor(cy);
    const float hs = size * 0.34f;
    drawLine(cx, cy - hs, cx, cy + hs * 0.45f, 1.9f, color);
    drawLine(cx - hs * 0.55f, cy - hs * 0.05f, cx, cy + hs * 0.48f, 1.9f, color);
    drawLine(cx + hs * 0.55f, cy - hs * 0.05f, cx, cy + hs * 0.48f, 1.9f, color);
    drawLine(cx - hs * 0.82f, cy + hs * 0.90f, cx + hs * 0.82f, cy + hs * 0.90f, 1.9f, color);
}

void PS5Renderer::drawMoreDotsIcon(float cx, float cy, float size, Color color) {
    cx = std::floor(cx);
    cy = std::floor(cy);
    const float gap = size * 0.28f;
    const float r = size * 0.095f;
    drawCircle(cx - gap, cy, r, color, 12);
    drawCircle(cx,       cy, r, color, 12);
    drawCircle(cx + gap, cy, r, color, 12);
}

void PS5Renderer::drawHeartIcon(float cx, float cy, float size, Color color, bool filled) {
    const float r = size * 0.21f;
    if (filled) {
        drawCircle(cx - r * 0.85f, cy - r * 0.35f, r, color, 14);
        drawCircle(cx + r * 0.85f, cy - r * 0.35f, r, color, 14);
        std::vector<Vertex2D> tri = {
            {cx - r * 1.72f, cy - r * 0.05f, 0, 0, color.r, color.g, color.b, color.a},
            {cx + r * 1.72f, cy - r * 0.05f, 0, 0, color.r, color.g, color.b, color.a},
            {cx,             cy + r * 1.85f, 0, 0, color.r, color.g, color.b, color.a}
        };
        drawUntexturedArrays(GL_TRIANGLES, tri);
    } else {
        drawArc(cx - r * 0.85f, cy - r * 0.30f, r, 1.7f, kPi * 0.85f, kPi * 2.0f, color, 12);
        drawArc(cx + r * 0.85f, cy - r * 0.30f, r, 1.7f, kPi * 1.0f,  kPi * 2.15f, color, 12);
        drawLine(cx - r * 1.65f, cy + r * 0.05f, cx, cy + r * 1.75f, 1.7f, color);
        drawLine(cx + r * 1.65f, cy + r * 0.05f, cx, cy + r * 1.75f, 1.7f, color);
    }
}

void PS5Renderer::drawSpeakerIcon(float cx, float cy, float size, Color color, bool muted) {
    const float s = size * 0.45f;
    // Speaker body + horn
    drawRect(cx - s * 0.85f, cy - s * 0.38f, s * 0.46f, s * 0.76f, color);
    std::vector<Vertex2D> cone = {
        {cx - s * 0.42f, cy - s * 0.38f, 0, 0, color.r, color.g, color.b, color.a},
        {cx + s * 0.18f, cy - s * 0.82f, 0, 0, color.r, color.g, color.b, color.a},
        {cx - s * 0.42f, cy + s * 0.38f, 0, 0, color.r, color.g, color.b, color.a},
        {cx + s * 0.18f, cy + s * 0.82f, 0, 0, color.r, color.g, color.b, color.a}
    };
    drawUntexturedArrays(GL_TRIANGLE_STRIP, cone);
    if (muted) {
        drawLine(cx + s * 0.35f, cy - s * 0.38f, cx + s * 0.95f, cy + s * 0.38f, 1.8f, Color::hex(0xf87171, color.a));
        drawLine(cx + s * 0.95f, cy - s * 0.38f, cx + s * 0.35f, cy + s * 0.38f, 1.8f, Color::hex(0xf87171, color.a));
    } else {
        drawArc(cx + s * 0.18f, cy, s * 0.45f, 1.6f, -0.75f, 0.75f, color, 10);
        drawArc(cx + s * 0.18f, cy, s * 0.82f, 1.6f, -0.75f, 0.75f, color.withAlpha(color.a * 0.72f), 12);
    }
}

void PS5Renderer::drawCheckIcon(float cx, float cy, float size, Color color) {
    const float s = size * 0.36f;
    drawLine(cx - s * 0.75f, cy + s * 0.05f, cx - s * 0.12f, cy + s * 0.65f, 2.2f, color);
    drawLine(cx - s * 0.12f, cy + s * 0.65f, cx + s * 0.85f, cy - s * 0.55f, 2.2f, color);
}

void PS5Renderer::drawPsButtonGlyph(float cx, float cy, float diameter, PsButton btn, Color color) {
    const float r = diameter * 0.5f;
    drawCircleOutline(cx, cy, r, 1.3f, color.withAlpha(color.a * 0.78f), 20);
    const float s = r * 0.48f;
    switch (btn) {
        case PsButton::Cross:
            drawLine(cx - s, cy - s, cx + s, cy + s, 1.5f, color);
            drawLine(cx + s, cy - s, cx - s, cy + s, 1.5f, color);
            break;
        case PsButton::Circle:
            drawCircleOutline(cx, cy, s * 1.05f, 1.4f, color, 16);
            break;
        case PsButton::Triangle:
            drawLine(cx, cy - s * 1.15f, cx - s * 1.1f, cy + s * 0.85f, 1.4f, color);
            drawLine(cx, cy - s * 1.15f, cx + s * 1.1f, cy + s * 0.85f, 1.4f, color);
            drawLine(cx - s * 1.1f, cy + s * 0.85f, cx + s * 1.1f, cy + s * 0.85f, 1.4f, color);
            break;
        case PsButton::Square:
            drawRoundedRectOutline(cx - s, cy - s, s * 2.0f, s * 2.0f, 1.0f, 1.4f, color);
            break;
    }
}

float PS5Renderer::measureText(const std::string& utf8, FontWeight weight, float pixelSize) {
    FontAtlas* atlas = getOrBuildAtlas(weight, pixelSize);
    if (!atlas) return 0.0f;
    float w = 0.0f;
    size_t i = 0;
    while (i < utf8.size()) {
        uint32_t cp = nextUtf8(utf8, i);
        auto it = atlas->glyphs.find(cp);
        if (it != atlas->glyphs.end()) {
            w += it->second.xadvance;
        } else {
            auto sp = atlas->glyphs.find(' ');
            if (sp != atlas->glyphs.end()) w += sp->second.xadvance;
        }
    }
    return w;
}

void PS5Renderer::drawText(const std::string& utf8, float x, float y,
                           FontWeight weight, float pixelSize, Color color, float alignX) {
    if (utf8.empty() || color.a <= 0.001f) return;
    FontAtlas* atlas = getOrBuildAtlas(weight, pixelSize);
    if (!atlas || atlas->texId == 0) return;

    float penX = x;
    if (alignX > 0.001f) {
        penX -= measureText(utf8, weight, pixelSize) * alignX;
    }
    const float baselineY = std::floor(y + atlas->ascent);
    penX = std::floor(penX);

    std::vector<Vertex2D> verts;
    verts.reserve(utf8.size() * 6);

    size_t i = 0;
    while (i < utf8.size()) {
        uint32_t cp = nextUtf8(utf8, i);
        auto it = atlas->glyphs.find(cp);
        if (it == atlas->glyphs.end()) {
            it = atlas->glyphs.find('?');
            if (it == atlas->glyphs.end()) continue;
        }
        const GlyphInfo& g = it->second;
        if (g.x1 > g.x0 && g.y1 > g.y0) {
            const float gx0 = std::floor(penX + g.x0);
            const float gy0 = std::floor(baselineY + g.y0);
            const float gx1 = std::floor(penX + g.x1 + 0.5f);
            const float gy1 = std::floor(baselineY + g.y1 + 0.5f);

            verts.push_back({gx0, gy0, g.u0, g.v0, color.r, color.g, color.b, color.a});
            verts.push_back({gx1, gy0, g.u1, g.v0, color.r, color.g, color.b, color.a});
            verts.push_back({gx0, gy1, g.u0, g.v1, color.r, color.g, color.b, color.a});

            verts.push_back({gx1, gy0, g.u1, g.v0, color.r, color.g, color.b, color.a});
            verts.push_back({gx1, gy1, g.u1, g.v1, color.r, color.g, color.b, color.a});
            verts.push_back({gx0, gy1, g.u0, g.v1, color.r, color.g, color.b, color.a});
        }
        penX += g.xadvance;
    }

    drawTexturedArrays(GL_TRIANGLES, atlas->texId, verts);
}

void PS5Renderer::drawTextTruncated(const std::string& utf8, float x, float y, float maxWidth,
                                    FontWeight weight, float pixelSize, Color color) {
    if (measureText(utf8, weight, pixelSize) <= maxWidth) {
        drawText(utf8, x, y, weight, pixelSize, color);
        return;
    }
    const float ellipsisW = measureText("...", weight, pixelSize);
    const float budget = std::max(0.0f, maxWidth - ellipsisW);
    FontAtlas* atlas = getOrBuildAtlas(weight, pixelSize);
    if (!atlas) return;

    float w = 0.0f;
    size_t i = 0;
    size_t lastOk = 0;
    while (i < utf8.size()) {
        size_t prev = i;
        uint32_t cp = nextUtf8(utf8, i);
        auto it = atlas->glyphs.find(cp);
        float adv = (it != atlas->glyphs.end()) ? it->second.xadvance : (pixelSize * 0.45f);
        if (w + adv > budget) break;
        w += adv;
        lastOk = i;
        (void)prev;
    }
    drawText(utf8.substr(0, lastOk) + "...", x, y, weight, pixelSize, color);
}

void PS5Renderer::drawTextWrapped(const std::string& utf8, float x, float y, float maxWidth,
                                  int maxLines, FontWeight weight, float pixelSize,
                                  Color color, float lineSpacing) {
    if (utf8.empty() || maxLines <= 0) return;

    std::vector<std::string> words;
    std::string cur;
    for (char c : utf8) {
        if (c == ' ' || c == '\n' || c == '\r' || c == '\t') {
            if (!cur.empty()) {
                words.push_back(cur);
                cur.clear();
            }
        } else {
            cur.push_back(c);
        }
    }
    if (!cur.empty()) words.push_back(cur);

    std::vector<std::string> lines;
    std::string line;
    for (size_t i = 0; i < words.size(); ++i) {
        const std::string cand = line.empty() ? words[i] : (line + " " + words[i]);
        if (measureText(cand, weight, pixelSize) <= maxWidth || line.empty()) {
            line = cand;
        } else {
            lines.push_back(line);
            line = words[i];
            if (static_cast<int>(lines.size()) >= maxLines) {
                break;
            }
        }
    }
    if (!line.empty() && static_cast<int>(lines.size()) < maxLines) {
        lines.push_back(line);
    }

    const float stepY = pixelSize * lineSpacing;
    for (int l = 0; l < static_cast<int>(lines.size()) && l < maxLines; ++l) {
        if (l == maxLines - 1 && static_cast<int>(lines.size()) >= maxLines) {
            drawTextTruncated(lines[static_cast<size_t>(l)], x, y + l * stepY, maxWidth, weight, pixelSize, color);
        } else {
            drawText(lines[static_cast<size_t>(l)], x, y + l * stepY, weight, pixelSize, color);
        }
    }
}

void PS5Renderer::computeDeterministicPalette(const std::string& key, Color& c1, Color& c2, Color& c3) {
    static const uint32_t kPalettes[][3] = {
        {0x1e40af, 0x0f172a, 0x60a5fa}, // Gravity Blue
        {0x991b1b, 0x090d16, 0xf87171}, // Killzone Crimson
        {0x0f766e, 0x042f2e, 0x5eead4}, // Uncharted Teal
        {0xca8a04, 0x1e1b4b, 0xfde047}, // Persona Gold
        {0xd97706, 0x1e293b, 0xfcd34d}, // Tearaway Amber
        {0x0369a1, 0x090d16, 0x38bdf8}, // WipEout Sky
        {0xc2410c, 0x18181b, 0xfb923c}, // GTA Orange
        {0x15803d, 0x0f172a, 0x4ade80}, // Bully Emerald
        {0x581c87, 0x090d16, 0xd8b4fe}, // Castlevania Violet
        {0x1d4ed8, 0x172554, 0x93c5fd}, // Sonic Cobalt
        {0x334155, 0x020617, 0x94a3b8}  // Noir Slate
    };
    const uint32_t idx = fnv1a(key) % (sizeof(kPalettes) / sizeof(kPalettes[0]));
    c1 = Color::hex(kPalettes[idx][0]);
    c2 = Color::hex(kPalettes[idx][1]);
    c3 = Color::hex(kPalettes[idx][2]);
}

} // namespace ps5
