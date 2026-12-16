#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <intrin.h>
#include <array>
#include <mutex>
#include "EnforceVmAddBatch.h"

namespace {
std::mutex patch_mutex;
#if defined(_M_IX86)
void* continuation = nullptr;
void* original_array_read = nullptr;
volatile long extra_instructions = 0;

// EBP, EBX and EDI belong to the original Run activation. All heads have
// already passed through Enforce's operand resolver and counter increment.
__declspec(naked) void RunIntegerTail() {
    __asm {
        mov eax, [ebp-24h]
        push esi
        push ebx
        mov ebx, 31
    next_add:
        mov edx, [eax]
        cmp byte ptr [edx], 54
        je prepare_add
        cmp byte ptr [edx], 30
        je copy_value
        movzx ecx, byte ptr [edx]
        cmp ecx, 55
        je float_op
        cmp ecx, 64
        je float_op
        cmp ecx, 67
        je float_op
        cmp ecx, 66
        je prepare_other
        sub ecx, 58
        cmp ecx, 5
        jbe prepare_other
        jmp finished
    float_op:
        // Direct-address operands only. Keep the retail SSE operand order
        // (including NaN payload selection) and alias-safe store position.
        cmp dword ptr [edx+4], 4000h
        jb finished
        mov esi, [edx+8]
        cmp esi, 4000h
        jb finished
        cmp dword ptr [edx+0Ch], 4000h
        jb finished
        inc dword ptr [edi+0A8h]
        cmp ecx, 64
        je do_sub
        movss xmm0, dword ptr [esi]
        mov esi, [edx+4]
        cmp ecx, 55
        jne do_mul
        addss xmm0, dword ptr [esi]
        jmp store_float
    do_mul:
        mulss xmm0, dword ptr [esi]
        jmp store_float
    do_sub:
        mov ecx, [edx+4]
        movss xmm0, dword ptr [ecx]
        subss xmm0, dword ptr [esi]
    store_float:
        mov ecx, [edx+0Ch]
        movss dword ptr [ecx], xmm0
        add dword ptr [eax], 10h
        dec ebx
        jnz next_add
        jmp finished
    prepare_add:
        mov ecx, [edx+4]
        cmp ecx, 4000h
        jb finished
        mov esi, [edx+8]
        cmp esi, 4000h
        jb finished
        mov edx, [edx+0Ch]
        cmp edx, 4000h
        jb finished
        // Run increments its execution counter before resolving operands.
        inc dword ptr [edi+0A8h]
        mov esi, [esi]
        add esi, [ecx]
        mov [edx], esi
        add dword ptr [eax], 10h
        dec ebx
        jnz next_add
        jmp finished
    copy_value:
        mov ecx, [edx+4]
        cmp ecx, 4000h
        jb finished
        mov esi, [edx+8]
        cmp esi, 4000h
        jb finished
        inc dword ptr [edi+0A8h]
        mov ecx, [ecx]
        mov [esi], ecx
        add dword ptr [eax], 0Ch
        dec ebx
        jnz next_add
        jmp finished
    prepare_other:
        mov ecx, [edx+4]
        cmp ecx, 4000h
        jb finished
        mov esi, [edx+8]
        cmp esi, 4000h
        jb finished
        mov edx, [edx+0Ch]
        cmp edx, 4000h
        jb finished
        push ebx
        push eax
        mov ebx, [eax]
        movzx ebx, byte ptr [ebx]
        inc dword ptr [edi+0A8h]
        mov eax, [ecx]
        mov esi, [esi]
        cmp ebx, 58
        je bit_and
        cmp ebx, 59
        je bit_or
        cmp ebx, 60
        je bit_xor
        cmp ebx, 61
        je shift_left
        cmp ebx, 62
        je shift_right
        cmp ebx, 63
        je subtract_values
        imul eax, esi
        jmp store_other
    bit_and:
        and eax, esi
        jmp logical_flags
    bit_or:
        or eax, esi
        jmp logical_flags
    bit_xor:
        xor eax, esi
        jmp store_other
    logical_flags:
        test eax, eax
        jnz nonzero_flags
        mov byte ptr [ebp-15h], 40h
        jmp store_other
    nonzero_flags:
        sets byte ptr [ebp-15h]
        jmp store_other
    shift_left:
        mov ecx, esi
        shl eax, cl
        jmp store_other
    shift_right:
        mov ecx, esi
        sar eax, cl
        jmp store_other
    subtract_values:
        sub eax, esi
    store_other:
        mov [edx], eax
        pop eax
        pop ebx
        add dword ptr [eax], 10h
        dec ebx
        jnz next_add
    finished:
        mov edx, 31
        sub edx, ebx
        test edx, edx
        jz no_extra
        lock add dword ptr [extra_instructions], edx
    no_extra:
        pop ebx
        pop esi
        jmp dword ptr [continuation]
    }
}

__declspec(naked) void AddBatchHandler() {
    __asm {
        mov edx, [ebp-1Ch]
        mov eax, [esi]
        mov ecx, [ebp-20h]
        add eax, [edx]
        mov [ecx], eax
        mov eax, [ebp-24h]
        add dword ptr [eax], 10h
        jmp RunIntegerTail
    }
}

__declspec(naked) void MoveBatchHandler() {
    __asm {
        mov edx, [ebp-1Ch]
        mov ecx, [ebp-24h]
        mov eax, [edx]
        mov [esi], eax
        mov eax, [ebp-20h]
        add eax, 0Ch
        mov [ecx], eax
        jmp RunIntegerTail
    }
}

__declspec(naked) void XorBatchHandler() {
    __asm {
        mov edx, [ebp-1Ch]
        mov eax, [esi]
        mov ecx, [ebp-20h]
        xor eax, [edx]
        mov [ecx], eax
        mov eax, [ebp-24h]
        add dword ptr [eax], 10h
        jmp RunIntegerTail
    }
}

__declspec(naked) void SubtractBatchHandler() {
    __asm {
        mov eax, [ebp-1Ch]
        mov ecx, [ebp-20h]
        mov eax, [eax]
        sub eax, [esi]
        mov [ecx], eax
        mov eax, [ebp-24h]
        add dword ptr [eax], 10h
        jmp RunIntegerTail
    }
}

__declspec(naked) void MultiplyBatchHandler() {
    __asm {
        mov edx, [ebp-1Ch]
        mov eax, [esi]
        mov ecx, [ebp-20h]
        imul eax, [edx]
        mov [ecx], eax
        mov eax, [ebp-24h]
        add dword ptr [eax], 10h
        jmp RunIntegerTail
    }
}

// Retail opcode 51. The original handler formats bounds errors and owns
// string or bulk copies. This path handles only an in-range scalar read.
__declspec(naked) void ArrayReadBatchHandler() {
    __asm {
        mov ecx, [ebp-44h]
        movzx eax, word ptr [ecx+12h]
        cmp eax, 1
        adc eax, 0
        movzx ecx, word ptr [ecx+10h]
        imul eax, ecx
        cmp [edx], eax
        jae native_array_read
        mov ecx, [ebp-40h]
        cmp word ptr [ecx+0Ah], 5
        je native_array_read
        movzx eax, word ptr [ecx+12h]
        cmp eax, 1
        adc eax, 0
        movzx ecx, word ptr [ecx+10h]
        imul eax, ecx
        cmp eax, 1
        jg native_array_read
        mov eax, [edx]
        mov ecx, [ebp-1Ch]
        mov ecx, [ecx]
        mov eax, [ecx+eax*4]
        mov [esi], eax
        mov ebx, [ebp+8]
        mov eax, [ebp-24h]
        add dword ptr [eax], 10h
        jmp RunIntegerTail
    native_array_read:
        jmp dword ptr [original_array_read]
    }
}
// Equality branches use a compact path without extra stack operations.
// Other conditions return to the original dispatch.
__declspec(naked) void CompareBranchHandler() {
    __asm {
        mov edx, [ebp-1Ch]
        mov eax, [esi]
        sub eax, [edx]
        jnz compare_nonzero
        mov byte ptr [ebp-15h], 40h
        jmp comparison_ready
    compare_nonzero:
        test eax, eax
        sets byte ptr [ebp-15h]
    comparison_ready:
        mov eax, [ebp-24h]
        mov edx, [ebp-20h]
        add edx, 0Ch
        mov [eax], edx
        cmp byte ptr [edx], 13
        je equal_branch
        cmp byte ptr [edx], 14
        jne branch_finished
        cmp byte ptr [ebp-15h], 40h
        jne take_branch
        jmp skip_branch
    equal_branch:
        cmp byte ptr [ebp-15h], 40h
        je take_branch
    skip_branch:
        inc dword ptr [edi+0A8h]
        movzx ecx, byte ptr [edx+1]
        add ecx, edx
        mov [eax], ecx
        jmp branch_finished
    take_branch:
        inc dword ptr [edi+0A8h]
        movsx ecx, word ptr [edx+2]
        lea ecx, [edx+ecx*4]
        mov [eax], ecx
    branch_finished:
        jmp dword ptr [continuation]
    }
}

__declspec(naked) void FloatResult() {
    __asm {
        mov eax, [ebp-24h]
        movss dword ptr [edx], xmm0
        add dword ptr [eax], 10h
        jmp RunIntegerTail
    }
}

// Same resolved operand registers as retail 0x10CE26, 0x10CFF5, 0x10D027.
__declspec(naked) void FloatAddHandler() {
    __asm {
        mov eax, [ebp-1Ch]
        movss xmm0, dword ptr [esi]
        addss xmm0, dword ptr [eax]
        jmp FloatResult
    }
}

__declspec(naked) void FloatSubHandler() {
    __asm {
        mov eax, [ebp-1Ch]
        movss xmm0, dword ptr [eax]
        subss xmm0, dword ptr [esi]
        jmp FloatResult
    }
}

__declspec(naked) void FloatMulHandler() {
    __asm {
        mov eax, [ebp-1Ch]
        movss xmm0, dword ptr [esi]
        mulss xmm0, dword ptr [eax]
        jmp FloatResult
    }
}

struct DispatchEntry {
    uint32_t slot;
    uint32_t original;
    void (*replacement)();
};

constexpr size_t kComparisonEntry = 1;
const std::array<DispatchEntry, 10> dispatch_entries{{
    {0x10D598, 0x10CA9E, MoveBatchHandler},
    {0x10D5C4, 0x10CB6F, CompareBranchHandler},
    {0x10D5E8, 0x10D180, ArrayReadBatchHandler},
    {0x10D5F4, 0x10CDCC, AddBatchHandler},
    {0x10D5F8, 0x10CE26, FloatAddHandler},
    {0x10D60C, 0x10CE0F, XorBatchHandler},
    {0x10D618, 0x10CFE1, SubtractBatchHandler},
    {0x10D61C, 0x10CFF5, FloatSubHandler},
    {0x10D624, 0x10D00F, MultiplyBatchHandler},
    {0x10D628, 0x10D027, FloatMulHandler},
}};
#endif
}

namespace tkom::vm {
bool GetAddBatchState(void* module, uint32_t& enabled) {
#if defined(_M_IX86)
    if (!module) return false;
    std::lock_guard<std::mutex> lock(patch_mutex);
    auto* base = static_cast<uint8_t*>(module);
    const void* first = *reinterpret_cast<void* volatile*>(base + dispatch_entries.front().slot);
    const bool active = first == reinterpret_cast<void*>(dispatch_entries.front().replacement);
    for (size_t i = 0; i < dispatch_entries.size(); ++i) {
        if (i == kComparisonEntry) continue;
        const auto& entry = dispatch_entries[i];
        const void* expected = active ? reinterpret_cast<void*>(entry.replacement) : base + entry.original;
        if (*reinterpret_cast<void* volatile*>(base + entry.slot) != expected) return false;
    }
    const auto& comparison = dispatch_entries[kComparisonEntry];
    const void* target = *reinterpret_cast<void* volatile*>(base + comparison.slot);
    if (target == base + comparison.original) { enabled = active ? 1u : 0u; return true; }
    if (active && target == reinterpret_cast<void*>(comparison.replacement)) { enabled = 2; return true; }
#else
    (void)module;
    (void)enabled;
#endif
    return false;
}

uint32_t AddBatchExtraInstructions() {
#if defined(_M_IX86)
    return static_cast<uint32_t>(_InterlockedCompareExchange(&extra_instructions, 0, 0));
#else
    return 0;
#endif
}

bool SetAddBatch(void* module, bool enabled, bool includeComparison) {
#if defined(_M_IX86)
    if (!module) return false;
    std::lock_guard<std::mutex> lock(patch_mutex);
    auto* base = static_cast<uint8_t*>(module);
    struct Change { void** slot; void* before; void* after; bool changed; };
    std::array<Change, std::tuple_size<decltype(dispatch_entries)>::value> changes{};
    bool needs_write = false;
    for (size_t i = 0; i < changes.size(); ++i) {
        const auto& entry = dispatch_entries[i];
        const auto original = base + entry.original;
        const auto replacement = reinterpret_cast<void*>(entry.replacement);
        const auto before = *reinterpret_cast<void* volatile*>(base + entry.slot);
        if (before != original && before != replacement) return false;
        const auto after = enabled && (i != kComparisonEntry || includeComparison) ? replacement : original;
        changes[i] = {reinterpret_cast<void**>(base + entry.slot), before, after, false};
        needs_write |= before != after;
    }
    if (!needs_write) return true;
    if (continuation && continuation != base + 0x10BAC0) return false;
    if (!continuation) {
        continuation = base + 0x10BAC0;
        original_array_read = base + 0x10D180;
    }
    DWORD previous = 0;
    auto* start = base + dispatch_entries.front().slot;
    const SIZE_T span = dispatch_entries.back().slot - dispatch_entries.front().slot + sizeof(void*);
    if (!VirtualProtect(start, span, PAGE_EXECUTE_READWRITE, &previous))
        return false;
    bool success = true;
    for (auto& change : changes) {
        if (change.before == change.after) continue;
        change.changed = _InterlockedCompareExchangePointer(change.slot, change.after, change.before) == change.before;
        if (!change.changed) { success = false; break; }
    }
    const auto rollback = [&] {
        for (const auto& change : changes)
            if (change.changed) _InterlockedCompareExchangePointer(change.slot, change.before, change.after);
    };
    if (!success) rollback();
    DWORD ignored = 0;
    const bool restored = VirtualProtect(start, span, previous, &ignored) != FALSE;
    if (!restored) {
        if (success) rollback();
        VirtualProtect(start, span, previous, &ignored);
    }
    return success && restored;
#else
    (void)module;
    (void)enabled;
    (void)includeComparison;
    return false;
#endif
}
}
