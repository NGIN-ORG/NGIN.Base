/// @file ContiguousAllocator.hpp
/// @brief Keep checked-iterator metadata separate from fallible payload storage.
#pragma once

#include <memory>
#include <memory_resource>
#include <type_traits>
#include <vector>

namespace NGIN::Memory::detail
{
    // MSVC's checked vectors and strings rebind their allocator for a proxy
    // even in noexcept constructors. A user allocation failure there would
    // terminate before the owner can report it. Only use this adapter for
    // contiguous containers whose entire payload is an array of value_type.
    template<class Storage, class T = typename Storage::value_type>
    class ContiguousAllocator
    {
    public:
        using value_type = T;
        template<class U>
        struct rebind
        {
            using other = ContiguousAllocator<Storage, U>;
        };

        ContiguousAllocator() noexcept = default;
        ContiguousAllocator(Storage storage) noexcept : m_storage(storage) {}
        ContiguousAllocator(std::pmr::memory_resource* resource) noexcept
            requires std::is_constructible_v<Storage, std::pmr::memory_resource*>
            : m_storage(resource) {}

        template<class U>
        ContiguousAllocator(const ContiguousAllocator<Storage, U>& other) noexcept : m_storage(other.m_storage) {}

        [[nodiscard]] T* allocate(std::size_t count)
        {
            if constexpr (std::is_same_v<T, typename Storage::value_type>)
                return m_storage.allocate(count);
            else
                return std::allocator<T> {}.allocate(count);
        }

        void deallocate(T* pointer, std::size_t count) noexcept
        {
            if constexpr (std::is_same_v<T, typename Storage::value_type>)
                m_storage.deallocate(pointer, count);
            else
                std::allocator<T> {}.deallocate(pointer, count);
        }

        template<class U>
        bool operator==(const ContiguousAllocator<Storage, U>& other) const noexcept
        {
            return m_storage == other.m_storage;
        }

    private:
        template<class, class>
        friend class ContiguousAllocator;
        Storage m_storage;
    };

    template<class Storage>
#if defined(_MSVC_STL_VERSION) && _ITERATOR_DEBUG_LEVEL != 0
    using PayloadAllocator = ContiguousAllocator<Storage>;
#else
    using PayloadAllocator = Storage;
#endif

    template<class T>
    using ResourceVector = std::vector<T, PayloadAllocator<std::pmr::polymorphic_allocator<T>>>;
}// namespace NGIN::Memory::detail
