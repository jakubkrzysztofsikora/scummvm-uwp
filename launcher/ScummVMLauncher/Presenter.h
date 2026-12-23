// Draws the core's frame to the window: side art, then the smoothed game picture.
// Needs only an OpenGL 3.3 function loader, so it also runs in tests/presenter on a desktop.
#pragma once

#include <cstddef>
#include <string>

#ifndef APIENTRY
#define APIENTRY
#endif

// The game is painted in watercolour and dithered down to 256 colours. This averages pixels whose
// surroundings look alike, which removes the dither and keeps the ink lines.
static const char* const kUnditherFragment = R"GLSL(#version 330 core
in vec2 Pixel;
out vec4 FragColor;
uniform sampler2D Source;
uniform ivec2 InputSize;

vec3 pixel(ivec2 at) { return texelFetch(Source, clamp(at, ivec2(0), InputSize - 1), 0).rgb; }

vec3 surroundings(ivec2 at)
{
    return (4.0 * pixel(at)
        + 2.0 * (pixel(at + ivec2(1, 0)) + pixel(at - ivec2(1, 0)) + pixel(at + ivec2(0, 1)) + pixel(at - ivec2(0, 1)))
        + pixel(at + ivec2(1, 1)) + pixel(at - ivec2(1, 1)) + pixel(at + ivec2(1, -1)) + pixel(at - ivec2(1, -1))) / 16.0;
}

void main()
{
    ivec2 at = ivec2(Pixel);
    vec3 here = surroundings(at);
    vec3 total = vec3(0.0);
    float weights = 0.0;
    for (int y = -2; y <= 2; y++) {
        for (int x = -2; x <= 2; x++) {
            vec3 difference = surroundings(at + ivec2(x, y)) - here;
            float weight = exp(-float(x * x + y * y) / 2.88 - dot(difference, difference) * 52.0);
            total += weight * pixel(at + ivec2(x, y));
            weights += weight;
        }
    }
    FragColor = vec4(total / weights, 1.0);
}
)GLSL";

static const char* const kBicubicFragment = R"GLSL(#version 330 core
in vec2 Pixel;
out vec4 FragColor;
uniform sampler2D Source;
uniform ivec2 InputSize;

vec4 catmullRom(float t)
{
    return 0.5 * vec4(t * (t * (2.0 - t) - 1.0), t * t * (3.0 * t - 5.0) + 2.0, t * (t * (4.0 - 3.0 * t) + 1.0), t * t * (t - 1.0));
}

void main()
{
    vec2 position = Pixel - 0.5;
    ivec2 at = ivec2(floor(position));
    vec4 across = catmullRom(fract(position.x));
    vec4 down = catmullRom(fract(position.y));
    vec3 total = vec3(0.0);
    for (int y = 0; y < 4; y++)
        for (int x = 0; x < 4; x++)
            total += across[x] * down[y] * texelFetch(Source, clamp(at + ivec2(x, y) - 1, ivec2(0), InputSize - 1), 0).rgb;
    FragColor = vec4(clamp(total, 0.0, 1.0), 1.0);
}
)GLSL";

class Presenter
{
public:
    unsigned fbo = 0;
    unsigned windowFbo = 0;
    bool smooth = true;
    std::string error;

    // The core draws at 1:1 into the lower left corner of the frame texture.
    bool Init(void* (*load)(const char*), int width, int height)
    {
#define MAX_GL(name) if (!(name = reinterpret_cast<decltype(name)>(load("gl" #name)))) { error = "missing gl" #name; return false; }
        MAX_GL(GenFramebuffers) MAX_GL(BindFramebuffer) MAX_GL(FramebufferTexture2D) MAX_GL(CheckFramebufferStatus)
        MAX_GL(GenTextures) MAX_GL(BindTexture) MAX_GL(TexImage2D) MAX_GL(TexParameteri) MAX_GL(ActiveTexture)
        MAX_GL(CreateShader) MAX_GL(ShaderSource) MAX_GL(CompileShader) MAX_GL(GetShaderiv) MAX_GL(GetShaderInfoLog)
        MAX_GL(CreateProgram) MAX_GL(AttachShader) MAX_GL(LinkProgram) MAX_GL(GetProgramiv) MAX_GL(GetProgramInfoLog)
        MAX_GL(UseProgram) MAX_GL(GetUniformLocation) MAX_GL(Uniform1i) MAX_GL(Uniform2i) MAX_GL(Uniform2f)
        MAX_GL(GenVertexArrays) MAX_GL(BindVertexArray) MAX_GL(DrawArrays) MAX_GL(GetIntegerv) MAX_GL(IsEnabled)
        MAX_GL(Enable) MAX_GL(Disable) MAX_GL(Viewport) MAX_GL(PixelStorei) MAX_GL(BindBuffer) MAX_GL(DeleteTextures)
#undef MAX_GL
        State saved(*this);
        frameTexture = NewTexture(width, height, nullptr, false);
        softTexture = NewTexture(width, height, nullptr, false);
        if (!(fbo = Target(frameTexture)) || !(softFbo = Target(softTexture))) return false;
        GenVertexArrays(1, &vertexArray);
        plain = Program("#version 330 core\nin vec2 Pixel;\nout vec4 FragColor;\nuniform sampler2D Source;\n"
                        "void main() { FragColor = vec4(texture(Source, Pixel / vec2(textureSize(Source, 0))).rgb, 1.0); }\n");
        undither = Program(kUnditherFragment);
        bicubic = Program(kBicubicFragment);
        return CanSmooth();
    }

    bool CanSmooth() const { return softFbo && undither && bicubic; }

    // Top-down BGR rows without padding; replaces the previous art. Pass null to remove it.
    void SetArt(const void* bgr, int width, int height)
    {
        if (!plain) return;
        State saved(*this);
        if (artTexture) DeleteTextures(1, &artTexture);
        artTexture = bgr ? NewTexture(width, height, bgr, true) : 0;
        artWidth = width;
        artHeight = height;
    }

    bool HasArt() const { return artTexture != 0; }

    void DrawArt(int windowWidth, int windowHeight)
    {
        State saved(*this);
        Prepare(windowFbo, 0, 0, windowWidth, windowHeight);
        Draw(plain, artTexture, 0.f, (float)artHeight, (float)artWidth, 0.f);
    }

    // Returns false when the caller has to use its own blit, for example for the ScummVM menu.
    bool DrawFrame(int width, int height, int x, int y, int outWidth, int outHeight)
    {
        if (!smooth || !CanSmooth() || height > 480) return false;
        State saved(*this);
        Prepare(softFbo, 0, 0, width, height);
        Filter(undither, frameTexture, width, height);
        Prepare(windowFbo, x, y, outWidth, outHeight);
        Filter(bicubic, softTexture, width, height);
        return true;
    }

private:
    static const unsigned GL_FRAMEBUFFER_ = 0x8D40;

    unsigned frameTexture = 0, softTexture = 0, softFbo = 0, artTexture = 0, vertexArray = 0;
    unsigned plain = 0, undither = 0, bicubic = 0;
    int artWidth = 0, artHeight = 0;

    void (APIENTRY* GenFramebuffers)(int, unsigned*) = nullptr;
    void (APIENTRY* BindFramebuffer)(unsigned, unsigned) = nullptr;
    void (APIENTRY* FramebufferTexture2D)(unsigned, unsigned, unsigned, unsigned, int) = nullptr;
    unsigned (APIENTRY* CheckFramebufferStatus)(unsigned) = nullptr;
    void (APIENTRY* GenTextures)(int, unsigned*) = nullptr;
    void (APIENTRY* DeleteTextures)(int, const unsigned*) = nullptr;
    void (APIENTRY* BindTexture)(unsigned, unsigned) = nullptr;
    void (APIENTRY* TexImage2D)(unsigned, int, int, int, int, int, unsigned, unsigned, const void*) = nullptr;
    void (APIENTRY* TexParameteri)(unsigned, unsigned, int) = nullptr;
    void (APIENTRY* ActiveTexture)(unsigned) = nullptr;
    unsigned (APIENTRY* CreateShader)(unsigned) = nullptr;
    void (APIENTRY* ShaderSource)(unsigned, int, const char* const*, const int*) = nullptr;
    void (APIENTRY* CompileShader)(unsigned) = nullptr;
    void (APIENTRY* GetShaderiv)(unsigned, unsigned, int*) = nullptr;
    void (APIENTRY* GetShaderInfoLog)(unsigned, int, int*, char*) = nullptr;
    unsigned (APIENTRY* CreateProgram)() = nullptr;
    void (APIENTRY* AttachShader)(unsigned, unsigned) = nullptr;
    void (APIENTRY* LinkProgram)(unsigned) = nullptr;
    void (APIENTRY* GetProgramiv)(unsigned, unsigned, int*) = nullptr;
    void (APIENTRY* GetProgramInfoLog)(unsigned, int, int*, char*) = nullptr;
    void (APIENTRY* UseProgram)(unsigned) = nullptr;
    int (APIENTRY* GetUniformLocation)(unsigned, const char*) = nullptr;
    void (APIENTRY* Uniform1i)(int, int) = nullptr;
    void (APIENTRY* Uniform2i)(int, int, int) = nullptr;
    void (APIENTRY* Uniform2f)(int, float, float) = nullptr;
    void (APIENTRY* GenVertexArrays)(int, unsigned*) = nullptr;
    void (APIENTRY* BindVertexArray)(unsigned) = nullptr;
    void (APIENTRY* DrawArrays)(unsigned, int, int) = nullptr;
    void (APIENTRY* GetIntegerv)(unsigned, int*) = nullptr;
    unsigned char (APIENTRY* IsEnabled)(unsigned) = nullptr;
    void (APIENTRY* Enable)(unsigned) = nullptr;
    void (APIENTRY* Disable)(unsigned) = nullptr;
    void (APIENTRY* Viewport)(int, int, int, int) = nullptr;
    void (APIENTRY* PixelStorei)(unsigned, int) = nullptr;
    void (APIENTRY* BindBuffer)(unsigned, unsigned) = nullptr;

    // The core caches the GL state it has set, so everything touched here must be put back.
    struct State
    {
        Presenter& gl;
        int program = 0, unit = 0, texture = 0, array = 0, draw = 0, read = 0, unpack = 0, alignment = 0, rowLength = 0, viewport[4] = {};
        bool enabled[4] = {};
        static unsigned Capability(int i) { static const unsigned all[] = { 0x0BE2, 0x0C11, 0x0B71, 0x0B44 }; return all[i]; }

        explicit State(Presenter& presenter) : gl(presenter)
        {
            gl.GetIntegerv(0x8B8D, &program);
            gl.GetIntegerv(0x84E0, &unit);
            gl.ActiveTexture(0x84C0);
            gl.GetIntegerv(0x8069, &texture);
            gl.GetIntegerv(0x85B5, &array);
            gl.GetIntegerv(0x8CA6, &draw);
            gl.GetIntegerv(0x8CAA, &read);
            gl.GetIntegerv(0x88EF, &unpack);
            gl.GetIntegerv(0x0CF5, &alignment);
            gl.GetIntegerv(0x0CF2, &rowLength);
            gl.GetIntegerv(0x0BA2, viewport);
            for (int i = 0; i < 4; i++) enabled[i] = gl.IsEnabled(Capability(i)) != 0;
        }
        ~State()
        {
            for (int i = 0; i < 4; i++) (enabled[i] ? gl.Enable : gl.Disable)(Capability(i));
            gl.Viewport(viewport[0], viewport[1], viewport[2], viewport[3]);
            gl.PixelStorei(0x0CF2, rowLength);
            gl.PixelStorei(0x0CF5, alignment);
            gl.BindBuffer(0x88EC, unpack);
            gl.BindFramebuffer(0x8CA8, read);
            gl.BindFramebuffer(0x8CA9, draw);
            gl.BindVertexArray(array);
            gl.BindTexture(0x0DE1, texture);
            gl.ActiveTexture(unit);
            gl.UseProgram(program);
        }
    };

    unsigned NewTexture(int width, int height, const void* bgr, bool linear)
    {
        unsigned texture = 0;
        GenTextures(1, &texture);
        BindTexture(0x0DE1, texture);
        BindBuffer(0x88EC, 0);
        PixelStorei(0x0CF5, 1);
        PixelStorei(0x0CF2, 0);
        TexImage2D(0x0DE1, 0, 0x8058, width, height, 0, bgr ? 0x80E0 : 0x1908, 0x1401, bgr);
        for (unsigned filter : { 0x2800u, 0x2801u }) TexParameteri(0x0DE1, filter, linear ? 0x2601 : 0x2600);
        for (unsigned wrap : { 0x2802u, 0x2803u }) TexParameteri(0x0DE1, wrap, 0x812F);
        return texture;
    }

    unsigned Shader(unsigned type, const char* source)
    {
        unsigned shader = CreateShader(type);
        ShaderSource(shader, 1, &source, nullptr);
        CompileShader(shader);
        int ok = 0;
        GetShaderiv(shader, 0x8B81, &ok);
        if (ok) return shader;
        char log[1024] = {};
        GetShaderInfoLog(shader, sizeof(log), nullptr, log);
        error = log;
        return 0;
    }

    unsigned Program(const char* fragmentSource)
    {
        unsigned vertex = Shader(0x8B31,
            "#version 330 core\nuniform vec2 From;\nuniform vec2 To;\nout vec2 Pixel;\n"
            "void main() { vec2 corner = vec2(gl_VertexID & 1, gl_VertexID >> 1);\n"
            "Pixel = mix(From, To, corner); gl_Position = vec4(corner * 2.0 - 1.0, 0.0, 1.0); }\n");
        unsigned fragment = Shader(0x8B30, fragmentSource);
        if (!vertex || !fragment) return 0;
        unsigned program = CreateProgram();
        AttachShader(program, vertex);
        AttachShader(program, fragment);
        LinkProgram(program);
        int ok = 0;
        GetProgramiv(program, 0x8B82, &ok);
        if (ok) return program;
        char log[1024] = {};
        GetProgramInfoLog(program, sizeof(log), nullptr, log);
        error = log;
        return 0;
    }

    unsigned Target(unsigned texture)
    {
        unsigned target = 0;
        GenFramebuffers(1, &target);
        BindFramebuffer(GL_FRAMEBUFFER_, target);
        FramebufferTexture2D(GL_FRAMEBUFFER_, 0x8CE0, 0x0DE1, texture, 0);
        if (CheckFramebufferStatus(GL_FRAMEBUFFER_) == 0x8CD5) return target;
        error = "framebuffer incomplete";
        return 0;
    }

    void Filter(unsigned program, unsigned texture, int width, int height)
    {
        UseProgram(program);
        Uniform2i(GetUniformLocation(program, "InputSize"), width, height);
        Draw(program, texture, 0.f, 0.f, (float)width, (float)height);
    }

    void Prepare(unsigned target, int x, int y, int width, int height)
    {
        BindFramebuffer(0x8CA9, target);
        for (int i = 0; i < 4; i++) Disable(State::Capability(i));
        Viewport(x, y, width, height);
    }

    void Draw(unsigned program, unsigned texture, float fromX, float fromY, float toX, float toY)
    {
        UseProgram(program);
        ActiveTexture(0x84C0);
        BindTexture(0x0DE1, texture);
        Uniform1i(GetUniformLocation(program, "Source"), 0);
        Uniform2f(GetUniformLocation(program, "From"), fromX, fromY);
        Uniform2f(GetUniformLocation(program, "To"), toX, toY);
        BindVertexArray(vertexArray);
        DrawArrays(5, 0, 4);
    }
};
