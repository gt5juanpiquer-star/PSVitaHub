#pragma once

#include <vitaGL.h>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace ps5 {

constexpr float SCREEN_W = 960.0f;
constexpr float SCREEN_H = 544.0f;

struct Color {
    float r = 1.0f;
    float g = 1.0f;
    float b = 1.0f;
    float a = 1.0f;

    static constexpr Color rgba(uint8_t r8, uint8_t g8, uint8_t b8, float alpha = 1.0f) {
        return {r8 / 255.0f, g8 / 255.0f, b8 / 255.0f, alpha};
    }

    static constexpr Color hex(uint32_t rgb, float alpha = 1.0f) {
        return {
            ((rgb >> 16) & 0xFF) / 255.0f,
            ((rgb >> 8) & 0xFF) / 255.0f,
            (rgb & 0xFF) / 255.0f,
            alpha
        };
    }

    Color withAlpha(float alpha) const { return {r, g, b, alpha}; }
};

enum class FontWeight : int {
    Light = 0,   // 300
    Regular = 1, // 400
    Medium = 2,  // 500
    Bold = 3     // 700
};

enum class PsButton : int {
    Cross,
    Circle,
    Triangle,
    Square
};

struct AmbientParticle {
    float x = 0.0f;
    float y = 0.0f;
    float r = 1.0f;
    float vx = 0.0f;
    float vy = 0.0f;
    float alpha = 0.3f;
    bool gold = false;
};

struct GlyphInfo {
    float x0 = 0, y0 = 0, x1 = 0, y1 = 0; // quad offsets relative to baseline
    float u0 = 0, v0 = 0, u1 = 0, v1 = 0; // atlas UVs
    float xadvance = 0;
    bool valid = false;
};

struct FontAtlas {
    GLuint texId = 0;
    int atlasW = 512;
    int atlasH = 512;
    float pixelSize = 16.0f;
    float ascent = 12.0f;
    float descent = -3.0f;
    float lineHeight = 18.0f;
    std::unordered_map<uint32_t, GlyphInfo> glyphs;
};

class PS5Renderer {
public:
    PS5Renderer() = default;
    ~PS5Renderer();

    bool init();
    void shutdown();

    void beginFrame(float dtSeconds);
    void endFrame(bool hasCommonDialog = false);

    // Dynamic ambient color (extracted from focused game cover)
    void setAmbientTarget(Color primary, Color secondary);
    Color currentAmbientPrimary() const { return ambientPrimary_; }

    // Background & Atmosphere
    void drawBaseBackground();
    void drawPS5WaveRibbon(float alpha = 1.0f);
    void drawAmbientGlow(float cx, float cy, float radius, Color color, float intensity);
    void drawParticles();
    void drawHeroScrim();
    void drawHubScrim();

    // Scissor clipping (screen-space top-left origin)
    void pushScissor(float x, float y, float w, float h);
    void popScissor();

    // Core 2D Primitives (hardware accelerated via VitaGL)
    void drawRect(float x, float y, float w, float h, Color color);
    void drawGradientRectV(float x, float y, float w, float h, Color top, Color bottom);
    void drawGradientRectH(float x, float y, float w, float h, Color left, Color right);
    void drawGradientRect4(float x, float y, float w, float h,
                           Color tl, Color tr, Color br, Color bl);

    void drawRoundedRect(float x, float y, float w, float h, float radius, Color color);
    void drawRoundedRectOutline(float x, float y, float w, float h, float radius,
                                float thickness, Color color);
    void drawRoundedRectGradientH(float x, float y, float w, float h, float radius,
                                  Color left, Color right);

    void drawCircle(float cx, float cy, float radius, Color color, int segments = 32);
    void drawCircleOutline(float cx, float cy, float radius, float thickness, Color color, int segments = 32);
    void drawArc(float cx, float cy, float radius, float thickness,
                 float startAngleRad, float endAngleRad, Color color, int segments = 36);
    void drawLine(float x0, float y0, float x1, float y1, float thickness, Color color);

    // Textured drawing
    void drawImage(GLuint texId, float x, float y, float w, float h,
                   Color tint = {1, 1, 1, 1},
                   float u0 = 0.0f, float v0 = 0.0f, float u1 = 1.0f, float v1 = 1.0f);
    void drawRoundedImage(GLuint texId, float x, float y, float w, float h, float radius,
                          Color tint = {1, 1, 1, 1},
                          float u0 = 0.0f, float v0 = 0.0f, float u1 = 1.0f, float v1 = 1.0f);

    // Blurred/softened cover fallback backdrop (with gentle Ken Burns zoom/pan motion)
    void drawBlurredCoverBackdrop(GLuint texId, float x, float y, float w, float h,
                                  Color fallbackPrimary, Color fallbackSecondary,
                                  float alpha = 1.0f, float kenBurnsProgress = 0.0f);

    // Cinematic Ken Burns backdrop (smooth zoom 1.00x -> 1.08x + subtle horizontal pan)
    void drawKenBurnsBackdrop(GLuint texId, float x, float y, float w, float h,
                              float progress01, int dirSign, float alpha = 1.0f);

    // Procedural clean cover fallback when texture is still downloading
    void drawProceduralCover(float x, float y, float w, float h, float radius,
                             Color c1, Color c2, Color c3, uint32_t seed, float brightness = 1.0f);

    // Exact PS5 Focus Ring (2.5px obsidian gap + 2.5px pure white border + breathing outer glow)
    void drawPS5FocusRing(float x, float y, float w, float h, float radius, float pulsePhase);
    void drawPS5DoubleFocusRing(float x, float y, float w, float h, float radius, float pulsePhase);
    void drawPS5PillFocusRing(float x, float y, float w, float h, float pulsePhase);

    // Vector Icons & PS Vita Hub Emblem / Boot Screen
    void drawVitaHubEmblem(float cx, float cy, float size, Color color);
    void drawBootSplash(float progress01, const std::string& statusText, float alpha = 1.0f);
    void releaseBootSplashTexture();
    void drawPSStoreBagIcon(float x, float y, float size, Color color);
    void drawSearchIcon(float cx, float cy, float size, Color color);
    void drawDownloadIcon(float cx, float cy, float size, Color color);
    void drawMoreDotsIcon(float cx, float cy, float size, Color color);
    void drawHeartIcon(float cx, float cy, float size, Color color, bool filled);
    void drawSpeakerIcon(float cx, float cy, float size, Color color, bool muted);
    void drawCheckIcon(float cx, float cy, float size, Color color);
    void drawPsButtonGlyph(float cx, float cy, float diameter, PsButton btn, Color color);

    // TrueType Text Rendering (Inter Light / Regular / Medium / Bold)
    float measureText(const std::string& utf8, FontWeight weight, float pixelSize);
    void drawText(const std::string& utf8, float x, float y, FontWeight weight, float pixelSize,
                  Color color, float alignX = 0.0f);
    void drawTextTruncated(const std::string& utf8, float x, float y, float maxWidth,
                           FontWeight weight, float pixelSize, Color color);
    void drawTextWrapped(const std::string& utf8, float x, float y, float maxWidth, int maxLines,
                         FontWeight weight, float pixelSize, Color color, float lineSpacing = 1.28f);

    float elapsedTime() const { return elapsedTime_; }

    // Palette helper
    static void computeDeterministicPalette(const std::string& key, Color& c1, Color& c2, Color& c3);

private:
    bool loadFontFile(FontWeight weight, const char* path);
    FontAtlas* getOrBuildAtlas(FontWeight weight, float pixelSize);
    FontAtlas* getOrBuildFallbackAtlas(float pixelSize);
    void createRadialGlowTexture();
    void loadBootSplashTexture();
    void initParticles();
    void updateParticles(float dt);

    struct ScissorRect {
        int x, y, w, h;
    };

    bool initialized_ = false;
    float elapsedTime_ = 0.0f;

    Color ambientPrimary_ = Color::hex(0x1e40af);
    Color ambientSecondary_ = Color::hex(0x0f172a);
    Color ambientTargetPrimary_ = Color::hex(0x1e40af);
    Color ambientTargetSecondary_ = Color::hex(0x0f172a);

    GLuint radialGlowTex_ = 0;
    GLuint bootSplashTex_ = 0;
    std::vector<AmbientParticle> particles_;
    std::vector<ScissorRect> scissorStack_;

    // Raw TTF bytes per weight
    std::vector<uint8_t> fontData_[4];
    // Cache key = (weight << 16) | roundedPxSize
    std::unordered_map<uint32_t, FontAtlas> fontAtlases_;
};

} // namespace ps5
