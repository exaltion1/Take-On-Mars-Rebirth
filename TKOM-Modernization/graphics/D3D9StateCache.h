#pragma once
// Shadow of a subset of IDirect3DDevice9 state. A call is redundant only when
// every byte already recorded matches. Unknown, reset, state-block, or a second
// thread forces the caller to forward. This does not touch the NVIDIA driver.
#include <cstdint>
#include <cstring>

namespace tkom::gfx {

class D3D9StateCache {
public:
    void Invalidate() { generation_ += 1; recording_ = false; disabled_ = false; owner_ = 0; }

    void Disable() { disabled_ = true; }

    void NoteThread(uint32_t thread) {
        if (!owner_) owner_ = thread;
        else if (owner_ != thread) disabled_ = true;
    }

    bool CanElide() const { return !disabled_ && !recording_; }

    // Returns true when the call is a proven no-op and was not recorded as new.
    bool ObserveRenderState(uint32_t state, uint32_t value) {
        if (state >= kRenderStates || !CanElide()) return false;
        Slot& slot = render_[state];
        if (slot.generation == generation_ && slot.value == value) return true;
        slot.generation = generation_;
        slot.value = value;
        return false;
    }

    bool ObserveSampler(uint32_t sampler, uint32_t type, uint32_t value) {
        if (sampler >= kSamplers || type >= kSamplerStates || !CanElide()) return false;
        Slot& slot = sampler_[sampler][type];
        if (slot.generation == generation_ && slot.value == value) return true;
        slot.generation = generation_;
        slot.value = value;
        return false;
    }

    bool ObserveTexture(uint32_t stage, const void* texture) {
        if (stage >= kSamplers || !CanElide()) return false;
        PointerSlot& slot = texture_[stage];
        if (slot.generation == generation_ && slot.value == texture) return true;
        slot.generation = generation_;
        slot.value = texture;
        return false;
    }

    bool ObserveShader(bool pixel, const void* shader) {
        PointerSlot& slot = pixel ? pixel_shader_ : vertex_shader_;
        if (!CanElide()) return false;
        if (slot.generation == generation_ && slot.value == shader) return true;
        slot.generation = generation_;
        slot.value = shader;
        return false;
    }

    bool ObserveStream(uint32_t stream, const void* buffer, uint32_t offset, uint32_t stride) {
        if (stream >= kStreams || !CanElide()) return false;
        Stream& slot = stream_[stream];
        if (slot.generation == generation_ && slot.buffer == buffer && slot.offset == offset && slot.stride == stride)
            return true;
        slot.generation = generation_;
        slot.buffer = buffer;
        slot.offset = offset;
        slot.stride = stride;
        return false;
    }

    bool ObserveFreq(uint32_t stream, uint32_t setting) {
        if (stream >= kStreams || !CanElide()) return false;
        Slot& slot = freq_[stream];
        if (slot.generation == generation_ && slot.value == setting) return true;
        slot.generation = generation_;
        slot.value = setting;
        return false;
    }

    bool ObserveFloats(bool pixel, uint32_t start, const float* data, uint32_t count) {
        if (!data || !count || start >= kRegisters || count > kRegisters - start || !CanElide()) return false;
        const uint32_t bytes = count * 4 * sizeof(float);
        FloatRegs& regs = pixel ? pixel_constants_ : vertex_constants_;
        bool same = true;
        for (uint32_t i = 0; i < count && same; ++i)
            same = regs.generation[start + i] == generation_ &&
                std::memcmp(regs.value[start + i], data + i * 4, 4 * sizeof(float)) == 0;
        if (same) return true;
        for (uint32_t i = 0; i < count; ++i) {
            regs.generation[start + i] = generation_;
            std::memcpy(regs.value[start + i], data + i * 4, 4 * sizeof(float));
        }
        (void)bytes;
        return false;
    }

    void BeginStateBlock() { recording_ = true; disabled_ = true; }

    uint32_t generation() const { return generation_; }

private:
    static constexpr uint32_t kRenderStates = 210;
    static constexpr uint32_t kSamplers = 8;
    static constexpr uint32_t kSamplerStates = 14;
    static constexpr uint32_t kStreams = 8;
    static constexpr uint32_t kRegisters = 256;

    struct Slot { uint32_t generation = 0; uint32_t value = 0; };
    struct PointerSlot { uint32_t generation = 0; const void* value = nullptr; };
    struct Stream { uint32_t generation = 0; const void* buffer = nullptr; uint32_t offset = 0; uint32_t stride = 0; };
    struct FloatRegs { uint32_t generation[kRegisters]{}; float value[kRegisters][4]{}; };

    uint32_t generation_ = 1;
    uint32_t owner_ = 0;
    bool recording_ = false;
    bool disabled_ = false;
    Slot render_[kRenderStates]{};
    Slot sampler_[kSamplers][kSamplerStates]{};
    PointerSlot texture_[kSamplers]{};
    PointerSlot vertex_shader_{}, pixel_shader_{};
    Stream stream_[kStreams]{};
    Slot freq_[kStreams]{};
    FloatRegs vertex_constants_{}, pixel_constants_{};
};

inline int SelfCheckStateCache() {
    D3D9StateCache cache;
    float a[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    float b[8] = {1, 2, 3, 4, 5, 6, 7, 9};
    if (cache.ObserveRenderState(7, 1)) return 1;
    if (!cache.ObserveRenderState(7, 1)) return 2;
    if (cache.ObserveRenderState(7, 2)) return 3;
    if (cache.ObserveFloats(false, 0, a, 2)) return 4;
    if (!cache.ObserveFloats(false, 0, a, 2)) return 5;
    if (cache.ObserveFloats(false, 1, b + 4, 1)) return 6;
    cache.Invalidate();
    if (cache.ObserveRenderState(7, 1)) return 7;
    cache.BeginStateBlock();
    if (cache.CanElide() || cache.ObserveRenderState(7, 1)) return 8;
    cache.Invalidate();
    cache.NoteThread(1);
    cache.NoteThread(2);
    if (cache.CanElide()) return 9;
    return 0;
}

} // namespace tkom::gfx
