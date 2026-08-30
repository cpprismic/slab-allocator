/**	@file SlabMemoryResource.cpp
	@brief Реализация класса SlabMemoryResource. */

#include "SlabMemoryResource.h"

#include <cstdlib>
#include <new>

#if defined(_WIN32)
	#include <malloc.h>
#endif

namespace
{
	void* aligned_fallback_allocate(std::size_t bytes, std::size_t alignment)
	{
#if defined(_WIN32)
		return _aligned_malloc(bytes, alignment);
#else
		// aligned_alloc требует size, кратный alignment
		return std::aligned_alloc(alignment, align_up(bytes, alignment));
#endif
	}

	void aligned_fallback_free(void* p) noexcept
	{
#if defined(_WIN32)
		_aligned_free(p);
#else
		std::free(p);
#endif
	}
}

SlabMemoryResource::SlabMemoryResource(std::uint32_t small_max) :
	small_max_(small_max)
{
	ASSERT(small_max_ >= 8 && small_max_ < SlabAllocator::align_point_size);
}

void SlabMemoryResource::reset()
{
	for (auto& b : buckets_)
		b->pool.reset();
}

void* SlabMemoryResource::do_allocate(std::size_t bytes, std::size_t alignment)
{
	if (fits_slab_profile(bytes, alignment))
	{
		std::uint32_t size_class = round_to_size_class(bytes);
		std::uint32_t align = alignment > sizeof(void*) ? static_cast<std::uint32_t>(alignment) : 0;
		Bucket* b = find_or_create_bucket(size_class, align);
		if (void* p = b->pool.allocate())
			return p;
	}
	if (void* p = fallback_allocate(bytes, alignment))
		return p;
	throw std::bad_alloc();	// контракт memory_resource: do_allocate не имеет права молча вернуть nullptr
}

void SlabMemoryResource::do_deallocate(void* p, std::size_t bytes, std::size_t alignment)
{
	if (fits_slab_profile(bytes, alignment))
	{
		std::uint32_t size_class = round_to_size_class(bytes);
		std::uint32_t align = alignment > sizeof(void*) ? static_cast<std::uint32_t>(alignment) : 0;
		Bucket* b = find_bucket(size_class, align);
		ASSERT(b != nullptr);
		b->pool.deallocate(p);
		return;
	}
	fallback_deallocate(p, bytes, alignment);
}

SlabMemoryResource::Bucket* SlabMemoryResource::find_or_create_bucket(std::uint32_t size_class, std::uint32_t align)
{
	if (Bucket* b = find_bucket(size_class, align))
		return b;
	buckets_.push_back(std::make_unique<Bucket>(size_class, align));
	return buckets_.back().get();
}

SlabMemoryResource::Bucket* SlabMemoryResource::find_bucket(std::uint32_t size_class, std::uint32_t align) const
{
	for (auto& b : buckets_)
		if (b->size_class == size_class && b->align == align)
			return b.get();
	return nullptr;
}

bool SlabMemoryResource::fits_slab_profile(std::size_t bytes, std::size_t alignment) const noexcept
{
	if (bytes > small_max_)
		return false;
	// align_ должен оставаться заметно меньше align_point_size - берём запас в 4 раза
	if (alignment >= SlabAllocator::align_point_size / 4)
		return false;
	return true;
}

std::uint32_t SlabMemoryResource::round_to_size_class(std::size_t bytes) noexcept
{
	std::uint32_t v = 8;	// SlabAllocator требует block_size_ >= 8
	while (v < bytes)
		v <<= 1;
	return v;
}

void* SlabMemoryResource::fallback_allocate(std::size_t bytes, std::size_t alignment)
{
	if (alignment > alignof(std::max_align_t))
		return aligned_fallback_allocate(bytes, alignment);
	return os_alloc(bytes);
}

void SlabMemoryResource::fallback_deallocate(void* p, std::size_t /*bytes*/, std::size_t alignment) noexcept
{
	if (alignment > alignof(std::max_align_t))
		aligned_fallback_free(p);
	else
		os_free(p);
}
