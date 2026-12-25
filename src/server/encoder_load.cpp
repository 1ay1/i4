// src/server/encoder_load.cpp — i4d's side of i4-encoder.so.
#include "encoder.hpp"

#include <cstdio>
#include <filesystem>

#include <dlfcn.h>

namespace i4::server {

Encoder::Encoder(bool wanted) {
    if (!wanted) return;
    std::error_code ec;
    const auto beside = std::filesystem::read_symlink("/proc/self/exe", ec).parent_path() / "i4-encoder.so";
    // Never closed: streams, and the drivers' own threads, are its code.
    void* lib = ::dlopen(beside.c_str(), RTLD_NOW | RTLD_LOCAL);
    auto* make = lib == nullptr ? nullptr : reinterpret_cast<decltype(&i4_encoder)>(::dlsym(lib, "i4_encoder"));
    if (make == nullptr) {
        const char* why = ::dlerror();
        std::fprintf(stderr, "i4d: GPU video encoding off: %s\n", why ? why : "no i4-encoder.so");
        return;
    }
    gpu_.reset(make());
    if (!available()) std::fprintf(stderr, "i4d: GPU video encoding off: %s\n", gpu_->why().c_str());
}

std::vector<link::up::Format> Encoder::formats() const {
    return available() ? gpu_->formats() : std::vector<link::up::Format>{};
}
Encoder::StreamPtr Encoder::stream() { return available() ? gpu_->stream() : nullptr; }
std::optional<link::down::Video> Encoder::encode(Stream& s, const DmabufFrame& f, bool keyframe) {
    return available() ? gpu_->encode(s, f, keyframe) : std::nullopt;
}
std::optional<Encoder::Changes> Encoder::changes(Stream& s, const DmabufFrame& f) {
    return available() ? gpu_->changes(s, f) : std::nullopt;
}
std::optional<std::vector<std::byte>> Encoder::read(const DmabufFrame& f, const std::vector<std::array<int, 4>>& rects) {
    return available() ? gpu_->read(f, rects) : std::nullopt;
}
void Encoder::refresh(Stream& s) {
    if (available()) gpu_->refresh(s);
}
void Encoder::forget(std::uint64_t buffer) {
    if (available()) gpu_->forget(buffer);
}

}  // namespace i4::server
