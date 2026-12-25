// src/app/conform_gpu.cpp — GPU buffers of known pixels, for i4-conform's
// applications to show.
//
// A texture, filled from memory, exported as a dmabuf: in whatever layout
// this GPU's driver keeps textures, as an application's own would be. No
// window system is involved, and nothing is drawn.

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <unistd.h>

#include <array>
#include <vector>

#include "conform.hpp"

namespace i4::conform {

struct Gpu::Impl {
    EGLDisplay display = EGL_NO_DISPLAY;
    EGLContext context = EGL_NO_CONTEXT;
    PFNEGLEXPORTDMABUFIMAGEQUERYMESAPROC query = nullptr;
    PFNEGLEXPORTDMABUFIMAGEMESAPROC take = nullptr;
    std::vector<GLuint> textures;  // each is a buffer's memory

    ~Impl() {
        if (context != EGL_NO_CONTEXT) {
            glDeleteTextures(static_cast<GLsizei>(textures.size()), textures.data());
            eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            eglDestroyContext(display, context);
        }
    }

    bool open() {
        const auto devices_of = reinterpret_cast<PFNEGLQUERYDEVICESEXTPROC>(eglGetProcAddress("eglQueryDevicesEXT"));
        const auto display_of = reinterpret_cast<PFNEGLGETPLATFORMDISPLAYEXTPROC>(eglGetProcAddress("eglGetPlatformDisplayEXT"));
        if (!devices_of || !display_of) return false;
        std::array<EGLDeviceEXT, 8> devices{};
        EGLint n = 0;
        if (!devices_of(static_cast<EGLint>(devices.size()), devices.data(), &n) || n == 0) return false;
        display = display_of(EGL_PLATFORM_DEVICE_EXT, devices[0], nullptr);
        if (display == EGL_NO_DISPLAY || !eglInitialize(display, nullptr, nullptr)) return false;
        eglBindAPI(EGL_OPENGL_ES_API);
        const EGLint attributes[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_NONE};
        context = eglCreateContext(display, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, attributes);
        if (context == EGL_NO_CONTEXT || !eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, context)) return false;
        query = reinterpret_cast<PFNEGLEXPORTDMABUFIMAGEQUERYMESAPROC>(eglGetProcAddress("eglExportDMABUFImageQueryMESA"));
        take = reinterpret_cast<PFNEGLEXPORTDMABUFIMAGEMESAPROC>(eglGetProcAddress("eglExportDMABUFImageMESA"));
        return query != nullptr && take != nullptr;
    }
};

Gpu::Gpu() : p_(std::make_unique<Impl>()) {
    if (!p_->open()) p_.reset();
}
Gpu::~Gpu() = default;

GpuBuffer::~GpuBuffer() {
    for (const auto& p : planes)
        if (p.fd >= 0) ::close(p.fd);
}

std::unique_ptr<GpuBuffer> Gpu::buffer(std::int32_t width, std::int32_t height, std::span<const std::uint32_t> argb) {
    if (!p_ || argb.size() != static_cast<std::size_t>(width) * static_cast<std::size_t>(height)) return nullptr;
    // GL takes R,G,B,A bytes.
    std::vector<std::uint32_t> abgr(argb.begin(), argb.end());
    for (auto& p : abgr) p = (p & 0xff00ff00u) | ((p & 0xffu) << 16) | ((p >> 16) & 0xffu);
    GLuint texture = 0;
    glGenTextures(1, &texture);
    p_->textures.push_back(texture);
    glBindTexture(GL_TEXTURE_2D, texture);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, width, height);
    const auto image = eglCreateImage(p_->display, p_->context, EGL_GL_TEXTURE_2D,
                                      reinterpret_cast<EGLClientBuffer>(static_cast<std::uintptr_t>(texture)), nullptr);
    if (image == EGL_NO_IMAGE) return nullptr;

    auto made = std::make_unique<GpuBuffer>();
    int fourcc = 0, count = 0;
    std::array<EGLuint64KHR, 4> modifiers{};
    std::array<int, 4> fds{-1, -1, -1, -1};
    std::array<EGLint, 4> strides{}, offsets{};
    const bool ok = p_->query(p_->display, image, &fourcc, &count, nullptr) && count >= 1 && count <= 4 &&
                    p_->query(p_->display, image, &fourcc, &count, modifiers.data()) &&
                    p_->take(p_->display, image, fds.data(), strides.data(), offsets.data());
    eglDestroyImage(p_->display, image);
    if (!ok) return nullptr;
    // Only now: NVIDIA's driver gives a texture new memory to export it, and
    // leaves what it held behind.
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, abgr.data());
    glFinish();
    made->width = width, made->height = height;
    made->fourcc = static_cast<std::uint32_t>(fourcc), made->modifier = modifiers[0];
    for (std::size_t i = 0; i < static_cast<std::size_t>(count); ++i)
        // One file may hold every plane: it is then given once.
        made->planes.push_back({fds[i] >= 0 ? fds[i] : ::dup(fds[0]), static_cast<std::uint32_t>(offsets[i]),
                                static_cast<std::uint32_t>(strides[i])});
    return made;
}

}  // namespace i4::conform
