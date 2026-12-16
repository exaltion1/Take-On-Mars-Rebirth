#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace tkom::patch {

enum class Phase : uint8_t {
    Clean,
    Installed,
    RecoveryRequired
};

enum class ApplyResult : uint8_t {
    Installed,
    Rejected,
    Restored,
    RecoveryRequired
};

struct Operations {
    void* context;
    bool (*read)(void*, void*, uint8_t*, size_t);
    bool (*write)(void*, void*, const uint8_t*, size_t);
    bool (*protect)(void*, void*, size_t, uint32_t, uint32_t*);
    bool (*query_protection)(void*, void*, uint32_t*);
    bool (*flush)(void*, void*, size_t);
    uint32_t writable_protection;
};

template <size_t Size>
struct Transaction {
    void* target = nullptr;
    std::array<uint8_t, Size> original{};
    std::array<uint8_t, Size> replacement{};
    uint32_t original_protection = 0;
    Phase phase = Phase::Clean;
    bool initialized = false;
};

template <size_t Size>
bool ReadBytes(const Operations& operations, void* target, std::array<uint8_t, Size>& bytes) {
    return operations.read && operations.read(operations.context, target, bytes.data(), bytes.size());
}

template <size_t Size>
bool IsOwnedBytes(const std::array<uint8_t, Size>& bytes, const Transaction<Size>& transaction) {
    for (size_t i = 0; i < Size; ++i) {
        if (bytes[i] != transaction.original[i] && bytes[i] != transaction.replacement[i]) return false;
    }
    return true;
}

constexpr uint32_t kPageExecuteReadWrite = 0x40;
constexpr uint32_t kPageExecuteWriteCopy = 0x80;

// Unmodified image pages report PAGE_EXECUTE_WRITECOPY after a successful
// PAGE_EXECUTE_READWRITE request; both allow the patch write.
inline bool ProtectionMatches(uint32_t actual, uint32_t desired) {
    return actual == desired ||
        (desired == kPageExecuteReadWrite && actual == kPageExecuteWriteCopy);
}

template <size_t Size>
bool SetProtection(const Operations& operations, Transaction<Size>& transaction, uint32_t desired) {
    uint32_t ignored = 0;
    if (operations.protect)
        operations.protect(operations.context, transaction.target, Size, desired, &ignored);
    uint32_t actual = 0;
    return operations.query_protection &&
        operations.query_protection(operations.context, transaction.target, &actual) &&
        ProtectionMatches(actual, desired);
}

template <size_t Size>
bool Restore(Transaction<Size>& transaction, const Operations& operations) {
    if (!transaction.initialized) return true;
    transaction.phase = Phase::RecoveryRequired;

    std::array<uint8_t, Size> current{};
    uint32_t protection = 0;
    if (!ReadBytes(operations, transaction.target, current) ||
        !IsOwnedBytes(current, transaction) ||
        !operations.query_protection ||
        !operations.query_protection(operations.context, transaction.target, &protection))
        return false;

    if (current != transaction.original) {
        if (!ProtectionMatches(protection, operations.writable_protection) &&
            !SetProtection(operations, transaction, operations.writable_protection))
            return false;
        {
            if (!operations.write ||
                (!operations.write(operations.context, transaction.target,
                    transaction.original.data(), transaction.original.size()) &&
                    (!ReadBytes(operations, transaction.target, current) ||
                        current != transaction.original)))
                return false;
            if (!ReadBytes(operations, transaction.target, current) ||
                current != transaction.original)
                return false;
        }
    }

    if (!operations.flush ||
        !operations.flush(operations.context, transaction.target, Size))
        return false;

    if (!operations.query_protection(operations.context, transaction.target, &protection))
        return false;
    if (protection != transaction.original_protection) {
        uint32_t ignored = 0;
        if (operations.protect)
            operations.protect(operations.context, transaction.target, Size,
                transaction.original_protection, &ignored);
        if (!operations.query_protection(operations.context, transaction.target, &protection) ||
            protection != transaction.original_protection)
            return false;
    }

    if (!ReadBytes(operations, transaction.target, current) ||
        current != transaction.original ||
        !operations.query_protection(operations.context, transaction.target, &protection) ||
        protection != transaction.original_protection)
        return false;

    transaction.phase = Phase::Clean;
    transaction.initialized = false;
    transaction.target = nullptr;
    return true;
}

template <size_t Size>
bool StabilizeInstalled(Transaction<Size>& transaction, const Operations& operations) {
    if (!transaction.initialized) return false;
    transaction.phase = Phase::RecoveryRequired;

    std::array<uint8_t, Size> current{};
    uint32_t protection = 0;
    if (!ReadBytes(operations, transaction.target, current) ||
        !IsOwnedBytes(current, transaction) ||
        !operations.query_protection ||
        !operations.query_protection(operations.context, transaction.target, &protection))
        return false;

    if (current != transaction.replacement) {
        if (!ProtectionMatches(protection, operations.writable_protection) &&
            !SetProtection(operations, transaction, operations.writable_protection))
            return false;
        {
            if (!operations.write ||
                (!operations.write(operations.context, transaction.target,
                    transaction.replacement.data(), transaction.replacement.size()) &&
                    (!ReadBytes(operations, transaction.target, current) ||
                        current != transaction.replacement)))
                return false;
            if (!ReadBytes(operations, transaction.target, current) ||
                current != transaction.replacement)
                return false;
        }
    }

    if (!operations.flush ||
        !operations.flush(operations.context, transaction.target, Size))
        return false;

    if (!operations.query_protection(operations.context, transaction.target, &protection))
        return false;
    if (protection != transaction.original_protection) {
        uint32_t ignored = 0;
        if (operations.protect)
            operations.protect(operations.context, transaction.target, Size,
                transaction.original_protection, &ignored);
        if (!operations.query_protection(operations.context, transaction.target, &protection) ||
            protection != transaction.original_protection)
            return false;
    }

    if (!ReadBytes(operations, transaction.target, current) ||
        current != transaction.replacement ||
        !operations.query_protection(operations.context, transaction.target, &protection) ||
        protection != transaction.original_protection)
        return false;

    transaction.phase = Phase::Installed;
    return true;
}

template <size_t Size>
ApplyResult Apply(Transaction<Size>& transaction, void* target,
    const std::array<uint8_t, Size>& original,
    const std::array<uint8_t, Size>& replacement,
    const Operations& operations) {
    transaction = {};
    if (!target || !operations.read || !operations.query_protection ||
        !operations.protect || !operations.write || !operations.flush)
        return ApplyResult::Rejected;

    transaction.target = target;
    transaction.original = original;
    transaction.replacement = replacement;
    std::array<uint8_t, Size> current{};
    if (!ReadBytes(operations, target, current) || current != original) {
        transaction = {};
        return ApplyResult::Rejected;
    }
    if (!operations.query_protection(operations.context, target,
            &transaction.original_protection)) {
        transaction = {};
        return ApplyResult::Rejected;
    }

    transaction.initialized = true;
    transaction.phase = Phase::RecoveryRequired;
    if (!SetProtection(operations, transaction, operations.writable_protection)) {
        if (Restore(transaction, operations)) return ApplyResult::Restored;
        return ApplyResult::RecoveryRequired;
    }

    operations.write(operations.context, target, replacement.data(), replacement.size());
    if (!ReadBytes(operations, target, current) || current != replacement ||
        !operations.flush(operations.context, target, Size)) {
        if (Restore(transaction, operations)) return ApplyResult::Restored;
        return ApplyResult::RecoveryRequired;
    }

    uint32_t ignored = 0;
    operations.protect(operations.context, target, Size,
        transaction.original_protection, &ignored);
    uint32_t protection = 0;
    if (!operations.query_protection(operations.context, target, &protection) ||
        protection != transaction.original_protection ||
        !ReadBytes(operations, target, current) || current != replacement) {
        if (Restore(transaction, operations)) return ApplyResult::Restored;
        return ApplyResult::RecoveryRequired;
    }

    transaction.phase = Phase::Installed;
    return ApplyResult::Installed;
}

} // namespace tkom::patch
