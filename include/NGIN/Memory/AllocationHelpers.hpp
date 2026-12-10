/// @file AllocationHelpers.hpp
/// @brief Safe construction/destruction helpers built atop AllocatorConcept.
#pragma once

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstring>
#include <limits>
#include <new>
#include <stdexcept>
#include <type_traits>
#include <utility>

#include <NGIN/Memory/AllocatorConcept.hpp>

namespace NGIN::Memory
{
    /// @brief Strong-guarantee byte reallocation convenience for NGIN allocators.
    /// @details On allocation failure the original block remains owned by the caller.
    template<AllocatorConcept A>
    [[nodiscard]] void* Reallocate(
            A&                allocator,
            void*             pointer,
            const std::size_t oldSize,
            const std::size_t newSize,
            const std::size_t alignment)
    {
        if (newSize == 0)
        {
            allocator.Deallocate(pointer, oldSize, alignment);
            return nullptr;
        }
        if (!pointer)
            return allocator.Allocate(newSize, alignment);

        void* replacement = allocator.Allocate(newSize, alignment);
        if (!replacement)
            return nullptr;
        std::memcpy(replacement, pointer, (std::min) (oldSize, newSize));
        allocator.Deallocate(pointer, oldSize, alignment);
        return replacement;
    }

    namespace detail
    {
        struct ArrayHeader
        {
            void*                          rawBase {nullptr};      // pointer returned by allocator (must be deallocated)
            std::size_t                    rawSizeInBytes {0};     // bytes passed to Allocate for rawBase
            std::size_t                    rawAlignmentInBytes {0};// alignment passed to Allocate for rawBase
            std::size_t                    count {0};              // number of elements
            std::uint32_t                  magic {0};              // sentinel for verification
            static constexpr std::uint32_t MAGIC = 0xA11A0C42u;    // 'A','ll','oc' stylized
        };
    }// namespace detail

    /// @brief Allocates storage and constructs one object with rollback on constructor failure.
    /// @tparam A Allocator type.
    /// @tparam T Object type.
    /// @tparam Args Constructor argument types.
    /// @param alloc Allocator used for storage.
    /// @param args Arguments forwarded to the object constructor.
    /// @return Pointer to the constructed object.
    /// @throws std::bad_alloc If storage cannot be allocated.
    template<AllocatorConcept A, class T, class... Args>
    [[nodiscard]] T* AllocateObject(A& alloc, Args&&... args)
    {
        void* mem = alloc.Allocate(sizeof(T), alignof(T));
        if (!mem)
            throw std::bad_alloc();
        try
        {
            return ::new (mem) T(std::forward<Args>(args)...);
        } catch (...)
        {
            alloc.Deallocate(mem, sizeof(T), alignof(T));
            throw;
        }
    }

    /// @brief Allocates and constructs one explicitly named object type.
    /// @tparam T Object type.
    /// @tparam A Allocator type.
    /// @tparam Args Constructor argument types.
    template<class T, AllocatorConcept A, class... Args>
    [[nodiscard]] T* AllocateObject(A& alloc, Args&&... args)
    {
        return AllocateObject<A, T>(alloc, std::forward<Args>(args)...);
    }

    /// @brief Destroys an object and releases its storage through the allocator.
    /// @param alloc Allocator that owns `ptr`.
    /// @param ptr Object pointer returned by `AllocateObject`; `nullptr` is accepted.
    template<AllocatorConcept A, class T>
    void DeallocateObject(A& alloc, T* ptr) noexcept(std::is_nothrow_destructible_v<T>)
    {
        if (!ptr)
            return;
        ptr->~T();
        alloc.Deallocate(ptr, sizeof(T), alignof(T));
    }

    /// @brief Allocates array storage without constructing any elements.
    /// @param alloc Allocator used for storage.
    /// @param count Number of elements for which storage is reserved.
    /// @return Aligned element storage, or `nullptr` when `count` is zero.
    /// @throws std::bad_alloc If the size overflows or allocation fails.
    template<AllocatorConcept A, class T>
    [[nodiscard]] T* AllocateArrayUninitialized(A& alloc, std::size_t count)
    {
        if (count == 0)
            return nullptr;
        constexpr std::size_t AAlign       = alignof(T);
        // The header sits immediately before the element region, so the region must be aligned
        // for both the elements and the header. Otherwise (e.g. T = char) the header could be
        // misaligned for allocators that honour only the requested alignment.
        constexpr std::size_t HeaderAlign  = alignof(detail::ArrayHeader);
        constexpr std::size_t RegionAlign  = AAlign > HeaderAlign ? AAlign : HeaderAlign;
        // Layout: raw: [ ... | header | (optional padding < RegionAlign) | elements ... ]
        // We align the ELEMENT region; header lives immediately before elements.
        if (count > (std::numeric_limits<std::size_t>::max() / sizeof(T)))
            throw std::bad_alloc();
        const std::size_t bytesForElems = count * sizeof(T);
        if (bytesForElems > std::numeric_limits<std::size_t>::max() - sizeof(detail::ArrayHeader) - (RegionAlign - 1))
            throw std::bad_alloc();
        const std::size_t rawSizeInBytes = bytesForElems + sizeof(detail::ArrayHeader) + (RegionAlign - 1);
        void*             raw            = alloc.Allocate(rawSizeInBytes, RegionAlign);
        if (!raw)
            throw std::bad_alloc();
        std::byte*     base         = static_cast<std::byte*>(raw);
        std::uintptr_t afterHeader  = reinterpret_cast<std::uintptr_t>(base + sizeof(detail::ArrayHeader));
        std::uintptr_t alignedAddr  = (afterHeader + (RegionAlign - 1)) & ~(static_cast<std::uintptr_t>(RegionAlign) - 1);
        T*             arr          = reinterpret_cast<T*>(alignedAddr);
        auto*          header       = reinterpret_cast<detail::ArrayHeader*>(arr) - 1;// header lives immediately before array
        header->rawBase             = raw;
        header->rawSizeInBytes      = rawSizeInBytes;
        header->rawAlignmentInBytes = RegionAlign;
        header->count               = count;
        header->magic               = detail::ArrayHeader::MAGIC;
        return arr;
    }

    /// @brief Allocates an array and value-initializes every element.
    /// @param alloc Allocator used for storage.
    /// @param count Number of elements to construct.
    /// @return Pointer to the first element, or `nullptr` when `count` is zero.
    template<AllocatorConcept A, class T>
    [[nodiscard]] T* AllocateArray(A& alloc, std::size_t count)
    {
        T* arr = AllocateArrayUninitialized<A, T>(alloc, count);
        if (!arr)
            return nullptr;
        std::size_t i = 0;
        try
        {
            for (; i < count; ++i)
                ::new (static_cast<void*>(&arr[i])) T();
        } catch (...)
        {
            for (std::size_t j = 0; j < i; ++j)
                arr[j].~T();
            // Recover header to free entire region.
            detail::ArrayHeader* header = reinterpret_cast<detail::ArrayHeader*>(arr) - 1;
            alloc.Deallocate(header->rawBase, header->rawSizeInBytes, header->rawAlignmentInBytes);
            throw;
        }
        return arr;
    }

    /// @brief Allocates and value-initializes an array of an explicitly named element type.
    /// @param alloc Allocator used for storage.
    /// @param count Number of elements to construct.
    template<class T, AllocatorConcept A>
    [[nodiscard]] T* AllocateArray(A& alloc, std::size_t count)
    {
        return AllocateArray<A, T>(alloc, count);
    }

    /// @brief Allocates an array and constructs every element from the same arguments.
    /// @param alloc Allocator used for storage.
    /// @param count Number of elements to construct.
    /// @param args Arguments copied into each element constructor.
    template<AllocatorConcept A, class T, class... Args>
    [[nodiscard]] T* AllocateArray(A& alloc, std::size_t count, const Args&... args)
    {
        T* arr = AllocateArrayUninitialized<A, T>(alloc, count);
        if (!arr)
            return nullptr;
        std::size_t i = 0;
        try
        {
            for (; i < count; ++i)
                ::new (static_cast<void*>(&arr[i])) T(args...);
        } catch (...)
        {
            for (std::size_t j = 0; j < i; ++j)
                arr[j].~T();
            detail::ArrayHeader* header = reinterpret_cast<detail::ArrayHeader*>(arr) - 1;
            alloc.Deallocate(header->rawBase, header->rawSizeInBytes, header->rawAlignmentInBytes);
            throw;
        }
        return arr;
    }

    /// @brief Destroys an allocated array in reverse order and releases its backing storage.
    /// @param alloc Allocator used by `AllocateArray`.
    /// @param ptr First element pointer returned by `AllocateArray`; `nullptr` is accepted.
    template<AllocatorConcept A, class T>
    void DeallocateArray(A& alloc, T* ptr) noexcept(std::is_nothrow_destructible_v<T>)
    {
        if (!ptr)
            return;
        detail::ArrayHeader* header = reinterpret_cast<detail::ArrayHeader*>(ptr) - 1;
        if (header->magic != detail::ArrayHeader::MAGIC)
            return;// corruption; debug assert below
#if defined(NGIN_DEBUG) || !defined(NDEBUG)
        if (!(header->count > 0 && header->count < (1ull << 40)))
        {
            // Likely memory corruption; abort in debug builds.
            assert(false && "AllocationHelpers::DeallocateArray header corruption detected");
            return;
        }
#endif
        std::size_t count = header->count;
        for (std::size_t i = count; i > 0; --i)
            ptr[i - 1].~T();
        alloc.Deallocate(header->rawBase, header->rawSizeInBytes, header->rawAlignmentInBytes);
    }
}// namespace NGIN::Memory
