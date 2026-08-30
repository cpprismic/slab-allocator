/**	@file SlabAllocator.cpp
	@brief Реализация класса SlabAllocator. */

#include "SlabAllocator.h"

SlabAllocator::SlabAllocator(std::uint32_t block_size, std::uint32_t align) :
	block_size_(block_size)
	, size_per_chunk_(initial_size_per_chunk)
	, max_size_per_chunk_(0)
	, align_(align)
	, near_chunk_(nullptr)
	, tail_(nullptr)
{
	ASSERT(block_size_ >= 8);

	if (block_size_ <= 256)
		max_size_per_chunk_ = 512 * 1024;
	else if (block_size_ < 512)
		max_size_per_chunk_ = 1024 * 1024;
	else
	{
		max_size_per_chunk_ = 2 * 1024 * 1024;
		ASSERT(false && "it allocator not effective for alloc big data blocks");
	}

	allocate_first_chunk();
}

SlabAllocator::~SlabAllocator()
{
	Chunk* r, *c = near_chunk_;
	while (c) { r = c; c = c->next; os_free(r->data_begin); }
}

void* SlabAllocator::allocate()
{
	if (!near_chunk_ && !allocate_first_chunk())
		return nullptr;

	if (near_chunk_->next_free)
	{
		return allocate_from_chunk(near_chunk_);
	}
	else
	{
		return allocate_from_new_chunk();
	}
}

void SlabAllocator::deallocate(void* data)
{
	// округляем адрес вниз до границы align_point_size и читаем записанный туда при
	// создании чанка указатель на его заголовок -- O(1) поиск владельца без перебора
	// цепи чанков
	void** ap = (void**)(align_up((size_t)data, align_point_size) - align_point_size);
	Chunk* chunk = (Chunk*)*ap;

	const bool was_full = (chunk->next_free == nullptr);

	// возвращаем блок в свободный список чанка прямо в его первых sizeof(void*)
	// байтах -- отдельной структуры данных под free-list не нужно.
	*((void**)data) = chunk->next_free;
	chunk->next_free = (std::uint8_t*)data;

	ASSERT(chunk->count > 0);
	chunk->count--;

	if (chunk->count == 0)
	{
		// чанк полностью опустел -- честно отдаём память ОС, если он не единственный
		// в цепи (единственный чанк остаётся "прогретым").
		if (chunk->prev)
			chunk->prev->next = chunk->next;
		else if (chunk->next)
			near_chunk_ = chunk->next;
		else
			return;

		if (chunk->next)
			chunk->next->prev = chunk->prev;

		if (chunk == tail_)
			tail_ = chunk->prev;

		ASSERT(near_chunk_ != nullptr);
		ASSERT(near_chunk_->prev == nullptr);

		os_free(chunk->data_begin);
		return;
	}

	if (was_full && chunk != near_chunk_)
	{
		// чанк только что вышел из состояния "полон" -- переставляем его в
		// голову цепи, независимо от состояния текущего near_chunk_
		if (chunk->prev) chunk->prev->next = chunk->next;
		if (chunk->next) chunk->next->prev = chunk->prev;
		if (chunk == tail_) tail_ = chunk->prev;

		chunk->prev = nullptr;
		chunk->next = near_chunk_;
		near_chunk_->prev = chunk;
		near_chunk_ = chunk;
	}
}

void SlabAllocator::reset()
{
#ifdef _DEBUG
	for (Chunk* c = near_chunk_; c; c = c->next)
		ASSERT(c->count == 0);
#endif
	Chunk* c = near_chunk_;
	while (c) { Chunk* r = c; c = c->next; os_free(r->data_begin); }

	near_chunk_ = tail_ = nullptr;
	size_per_chunk_ = initial_size_per_chunk;
}

FORCE_INLINE void SlabAllocator::update_count_per_chunk()
{
	if (size_per_chunk_ >= max_size_per_chunk_) return;
	size_per_chunk_ *= 2;
	size_per_chunk_ = std::min(size_per_chunk_, max_size_per_chunk_);
}

bool SlabAllocator::allocate_first_chunk()
{
	// первый чанк пула: создаём его и делаем единственным узлом цепи -- сам себе и
	// near_chunk_ (голова, откуда идёт allocate()), и tail_ (хвост).
	Chunk* c = align_ ? create_chunk_aligned(size_per_chunk_) : create_chunk(size_per_chunk_);
	if (!c)
		return false;

	c->next = nullptr;
	c->prev = nullptr;
	near_chunk_ = c;
	tail_ = c;
	return true;
}

FORCE_INLINE void* SlabAllocator::allocate_from_chunk(Chunk* chunk)
{
	ASSERT(chunk->next_free);
	void* current = chunk->next_free;
	void* next = *((void**)current);
	chunk->next_free = (std::uint8_t*)next;
	chunk->count++;

	if (!next)
	{
		// chunk только что выдал свой последний свободный блок -- он полон. Если он не
		// единственный в цепи, убираем его из головы и переставляем в хвост, а
		// следующий чанк становится новой головой (near_chunk_).
		if (chunk != tail_)
		{
			Chunk* new_head = chunk->next;
			new_head->prev = nullptr;
			near_chunk_ = new_head;

			chunk->prev = tail_;
			tail_->next = chunk;
			chunk->next = nullptr;
			tail_ = chunk;
		}
	}

	ASSERT(near_chunk_ != nullptr);
	ASSERT(near_chunk_->prev == nullptr);

	return current;
}

FORCE_INLINE void* SlabAllocator::allocate_from_new_chunk()
{
	// near_chunk_ исчерпан (next_free == nullptr) -- растим size_per_chunk_ (см.
	// update_count_per_chunk) и заводим новый чанк в голове цепи; старый near_chunk_
	// становится вторым узлом, а не хвостом -- он полон, но не единственный.
	update_count_per_chunk();
	Chunk* chunk = align_ ? create_chunk_aligned(size_per_chunk_) : create_chunk(size_per_chunk_);
	if (!chunk)
		return nullptr;

	ASSERT(near_chunk_ != nullptr);
	ASSERT(near_chunk_->prev == nullptr);
	chunk->next = near_chunk_;
	chunk->prev = nullptr;
	near_chunk_->prev = chunk;
	near_chunk_ = chunk;

	void* current = chunk->next_free;
	void* next = *((void**)current);
	chunk->next_free = (std::uint8_t*)next;
	chunk->count++;

	ASSERT(chunk->count < chunk->capacity);

	return current;
}

SlabAllocator::Chunk* SlabAllocator::create_chunk(size_t size)
{
	size_t chunk_size = size + align_point_size - 1;
	std::uint8_t* align_point;
	std::uint8_t* cd = (std::uint8_t*)os_alloc(chunk_size);
	if (!cd)
		return nullptr;
	align_point = (std::uint8_t*)align_up((size_t)cd, align_point_size);
	Chunk* header;
	std::uint8_t* data_end;

	if ((size_t)(align_point - cd) > sizeof(Chunk))
	{
		header = (Chunk*)cd;
		data_end = cd + chunk_size;
	}
	else
	{
		header = (Chunk*)((size_t)cd + chunk_size - sizeof(Chunk));
		data_end = (std::uint8_t*)header;
	}

	header->data_begin = cd;
	header->capacity = 0;
	header->count = 0;

	std::int32_t blocks_in_full_sector = (std::int32_t)((align_point_size - sizeof(void*)) / block_size_);

	std::uint8_t* ptr = align_point;
	std::uint8_t* ptr_next;
	void** last_block_header = nullptr;
	while (true)
	{
		ptr_next = (std::uint8_t*)align_up((size_t)ptr + 1, align_point_size);

		if (ptr + sizeof(void*) > data_end) break;

		*((void**)ptr) = header;

		std::uint8_t* first_block = ptr + sizeof(void*);

		if (ptr_next + sizeof(void*) > data_end)
		{
			if (data_end > ptr_next)
				data_end = ptr_next;
			if ((size_t)data_end - (size_t)ptr < block_size_)
			{
				if (last_block_header) *last_block_header = nullptr;
				break;
			}

			std::uint32_t count_in_last = (std::uint32_t)((size_t)data_end - (size_t)ptr - (size_t)sizeof(void*)) / block_size_;

			if (count_in_last > 0)
			{
				if (last_block_header) *last_block_header = first_block;

				ASSERT(count_in_last > 0);
				std::uint8_t* sector_ptr_end = first_block + block_size_ * count_in_last;
				while (first_block < sector_ptr_end)
				{
					*((void**)first_block) = first_block + block_size_;
					first_block += block_size_;
				}

				last_block_header = (void**)(first_block - block_size_);
				header->capacity += count_in_last;
			}
			if (last_block_header) *last_block_header = nullptr;
			break;
		}
		else
		{
			if (last_block_header) *last_block_header = first_block;

			std::uint8_t* sector_ptr_end = first_block + block_size_ * (size_t)blocks_in_full_sector;
			while (first_block < sector_ptr_end)
			{
				*((void**)first_block) = first_block + block_size_;
				first_block += block_size_;
			}

			last_block_header = (void**)(first_block - block_size_);
			header->capacity += blocks_in_full_sector;
		}

		if (last_block_header) *last_block_header = nullptr;

		ptr = ptr_next;
	}

	header->root = this;
	header->size = chunk_size;

	header->next_free = align_point + sizeof(void*);

	return header;
}

SlabAllocator::Chunk* SlabAllocator::create_chunk_aligned(size_t size)
{
	size_t chunk_size = size + align_point_size - 1;
	std::uint8_t* align_point;
	std::uint8_t* cd = (std::uint8_t*)os_alloc(chunk_size);
	if (!cd)
		return nullptr;
	align_point = (std::uint8_t*)align_up((size_t)cd, align_point_size);
	Chunk* header;
	std::uint8_t* data_end;

	if ((size_t)(align_point - cd) > sizeof(Chunk))
	{
		header = (Chunk*)cd;
		data_end = cd + chunk_size;
	}
	else
	{
		header = (Chunk*)((size_t)cd + chunk_size - sizeof(Chunk));
		data_end = (std::uint8_t*)header;
	}

	header->data_begin = cd;
	header->capacity = 0;
	header->count = 0;

	std::uint32_t bswa = align_up(block_size_, align_);
	std::uint32_t aligned_area_begin;
	if (align_ > sizeof(void*))
		aligned_area_begin = align_;
	else
		aligned_area_begin = (std::uint32_t)align_up(sizeof(void*), align_);
	std::uint32_t aligned_area_size = align_point_size - aligned_area_begin;
	std::uint32_t blocks_in_full_sector = aligned_area_size / bswa;
	if (aligned_area_size - (blocks_in_full_sector * bswa) >= block_size_)
		blocks_in_full_sector++;

	std::uint8_t* ptr = align_point;
	std::uint8_t* ptr_next;
	void** last_block_header = nullptr;
	while (true)
	{
		ptr_next = (std::uint8_t*)align_up((size_t)ptr + 1, align_point_size);

		if (ptr + sizeof(void*) > data_end) break;

		*((void**)ptr) = header;

		std::uint8_t* first_block = ptr + std::max<size_t>(sizeof(void*), align_);

		if (ptr_next + sizeof(void*) > data_end)
		{
			if (data_end > ptr_next)
				data_end = ptr_next;
			std::uint32_t last_area_size = (std::uint32_t)((size_t)data_end - (size_t)ptr);
			if (last_area_size < aligned_area_begin)
			{
				if (last_block_header) *last_block_header = nullptr;
				break;
			}

			std::uint32_t last_sector_aligned_area_size = last_area_size - aligned_area_begin;
			std::uint32_t count_in_last = last_sector_aligned_area_size / bswa;
			if (last_sector_aligned_area_size - (count_in_last * bswa) >= block_size_)
				count_in_last++;

			if (count_in_last > 0)
			{
				if (last_block_header) *last_block_header = first_block;

				ASSERT(count_in_last > 0);
				std::uint8_t* sector_ptr_end = first_block + bswa * count_in_last;
				while (first_block < sector_ptr_end)
				{
					*((void**)first_block) = first_block + bswa;
					first_block += bswa;
				}

				last_block_header = (void**)(first_block - bswa);
				header->capacity += count_in_last;
			}
			if (last_block_header) *last_block_header = nullptr;
			break;
		}
		else
		{
			if (last_block_header) *last_block_header = first_block;

			std::uint8_t* sector_ptr_end = first_block + bswa * (size_t)blocks_in_full_sector;
			while (first_block < sector_ptr_end)
			{
				*((void**)first_block) = first_block + bswa;
				first_block += bswa;
			}

			last_block_header = (void**)(first_block - bswa);
			header->capacity += blocks_in_full_sector;
		}

		if (last_block_header) *last_block_header = nullptr;

		ptr = ptr_next;
	}

	header->root = this;
	header->size = chunk_size;

	header->next_free = align_point + std::max<size_t>(sizeof(void*), align_);

	return header;
}
