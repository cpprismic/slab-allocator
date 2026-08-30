#pragma once

#include <memory>
#include <memory_resource>
#include <vector>

#include "SlabAllocator.h"

/**	@file SlabMemoryResource.h
	@brief Объявление класса SlabMemoryResource — обёртки над SlabAllocator под
	контракт std::pmr::memory_resource.

	@details
	Это один явно создаваемый пользователем объект — единая "ручка", на которую указывают
	`std::pmr`-контейнеры (`std::pmr::list`/`map`/`set`/`unordered_*`/`vector`/`deque`/
	`string`). Ребиндинг STL-контейнеров на implementation-defined внутренний узловой
	тип (`allocator_traits::rebind_alloc<Node>`) в мире `std::pmr` не подменяет ресурс —
	он лишь меняет байтовый размер запроса (`bytes`/`alignment` в `do_allocate`), а
	указатель на ресурс, которым пользуется контейнер, остаётся тем же объектом,
	который создал пользователь. Проблема недостижимости пула снаружи контейнера
	снимается этим по конструкции. */

/**	@class SlabMemoryResource
	@brief `std::pmr::memory_resource`, обслуживающий мелкие аллокации через набор
	`SlabAllocator`-пулов, сгруппированных по размерным классам (bucket'ам).

	@details
	Запрос `do_allocate(bytes, alignment)` округляется вверх до ближайшей степени
	двойки (size class) и ищется/лениво создаётся `SlabAllocator`-bucket под этот
	`(size_class, align)`. Запросы, не укладывающиеся в профиль (размер больше
	`small_max`, либо выравнивание, приближающееся к `SlabAllocator::align_point_size), 
	обслуживаются fallback'ом поверх `os_alloc`/аналога `aligned_alloc`, а не пулом — 
	той же схемой, что использует `std::pmr::unsynchronized_pool_resource` (маленькие 
	пулы + upstream для всего остального).

	`do_deallocate(p, bytes, alignment)` получает те же `bytes`/`alignment`, что были
	переданы в соответствующий `do_allocate` — это часть контракта `memory_resource`.
	Поэтому решение "это был slab-bucket или fallback" — чистая функция от
	`(bytes, alignment)`, не требует какой-либо разметки указателей.

	@warning Как и `SlabAllocator`, не потокобезопасен — тот же контракт "живёт как
	поле одного воркера/потока"; для потоковой локальности пользователь сам объявляет
	`thread_local SlabMemoryResource`.
	@warning Нельзя перемещать (move) экземпляр после того, как на него уже указывает
	хотя бы один `std::pmr`-контейнер — как и любой `memory_resource`, контейнеры
	хранят голый указатель на объект, а не владеют им. */
class SlabMemoryResource : public std::pmr::memory_resource
{
public:
	/**	@brief Конструирует ресурс.

		@param small_max Верхняя граница размера запроса (в байтах), который вообще
		имеет смысл обслуживать пулом; больше — сразу fallback. По умолчанию 256 —
		переиспользует профиль "8-256 байт" и порог `ASSERT(block_size_ >= 512)` 
		из конструктора `SlabAllocator`. */
	explicit SlabMemoryResource(std::uint32_t small_max = 256);

	SlabMemoryResource(const SlabMemoryResource&) = delete;
	SlabMemoryResource& operator=(const SlabMemoryResource&) = delete;

	/**	@brief Разом сбрасывает все бакеты сразу.

		@warning Тот же жёсткий контракт, что у `SlabAllocator::reset()`: ни одного
		живого объекта, выданного этим ресурсом (через любой из его bucket'ов), не
		должно оставаться — иначе неопределённое поведение.
		@note Естественное следствие архитектуры: все бакеты уже лежат в одном
		объекте, поэтому сброс — это просто обход `buckets_` и вызов
		`SlabAllocator::reset()` на каждом; отдельного механизма для bulk-сброса не
		требуется. */
	void reset();

protected:
	/**	@brief Выделяет `bytes` байт, выровненных на `alignment`.
		@param bytes Размер запроса в байтах.
		@param alignment Требуемое выравнивание.
		@return Указатель на память; никогда не `nullptr`.
		@throw std::bad_alloc При отказе аллокации — как и требует контракт
		`memory_resource`, `do_allocate` не имеет права молча вернуть `nullptr`. */
	void* do_allocate(std::size_t bytes, std::size_t alignment) override;

	/**	@brief Освобождает блок, ранее выданный `do_allocate` этого же ресурса.
		@param p Указатель, ранее возвращённый `do_allocate`.
		@param bytes Тот же размер, что был передан в соответствующий `do_allocate`.
		@param alignment То же выравнивание, что было передано в соответствующий
		`do_allocate`. */
	void  do_deallocate(void* p, std::size_t bytes, std::size_t alignment) override;

	/**	@brief Равенство по идентичности объекта — стандартная реализация для
		стейтфул-ресурсов без value-семантики. */
	bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override
	{
		return this == &other;
	}

private:
	/**	@brief Один размерный класс: `SlabAllocator`, обслуживающий блоки ровно
		`size_class` байт с выравниванием `align`. */
	struct Bucket
	{
		std::uint32_t size_class;
		std::uint32_t align;
		SlabAllocator pool;

		Bucket(std::uint32_t size_class_, std::uint32_t align_) :
			size_class(size_class_), align(align_), pool(size_class_, align_) {}
	};

	// std::unique_ptr<Bucket> — принципиально важно: SlabAllocator внутри Bucket не
	// объявляет move/copy-конструктор (см. SlabAllocator.h), поэтому хранение Bucket
	// по значению в std::vector привело бы к некорректному перемещению/копированию
	// (два SlabAllocator с одинаковыми near_chunk_/tail_) при реаллокации вектора.
	// unique_ptr даёт стабильный адрес Bucket и дешёвое, безопасное перемещение самого
	// вектора указателей без каких-либо изменений в SlabAllocator.
	std::vector<std::unique_ptr<Bucket>> buckets_;		///< Линейный список бакетов; малое ожидаемое число различных (size_class, align).
	std::uint32_t small_max_;							///< Верхняя граница размера запроса, обслуживаемого пулом.

	/**	@brief Ищет существующий bucket под `(size_class, align)`, создаёт при отсутствии.
		@return Указатель на bucket; никогда не `nullptr`. */
	Bucket* find_or_create_bucket(std::uint32_t size_class, std::uint32_t align);

	/**	@brief Ищет существующий bucket под `(size_class, align)`.
		@return Указатель на bucket, либо `nullptr`, если такого bucket'а ещё не было
		создано (не должно происходить в `do_deallocate` для указателя, ранее
		выданного `do_allocate` этого же ресурса — проверяется `ASSERT` вызывающим
		кодом). */
	Bucket* find_bucket(std::uint32_t size_class, std::uint32_t align) const;

	/**	@brief Проверяет, укладывается ли запрос в профиль, обслуживаемый пулом.
		@return `true`, если `bytes <= small_max_` и `alignment` не приближается к
		`SlabAllocator::align_point_size`. */
	bool fits_slab_profile(std::size_t bytes, std::size_t alignment) const noexcept;

	/**	@brief Округляет `bytes` вверх до ближайшей степени двойки, не меньше 8
		(минимальный `block_size_`, который принимает `SlabAllocator`). */
	static std::uint32_t round_to_size_class(std::size_t bytes) noexcept;

	/**	@brief Fallback-аллокация для запросов вне профиля пула.
		@details `alignment <= alignof(std::max_align_t)` — через `os_alloc`; больше —
		через платформенный aligned-alloc */
	static void* fallback_allocate(std::size_t bytes, std::size_t alignment);

	/**	@brief Fallback-освобождение, симметричное `fallback_allocate` — решение,
		каким способом было аллоцировано, пересчитывается из тех же `bytes`/`alignment`. */
	static void fallback_deallocate(void* p, std::size_t bytes, std::size_t alignment) noexcept;

#ifdef _DEBUG
public:
	/**	@brief Суммарное число чанков по всем бакетам.
		@return Сумма `SlabAllocator::debug_chunk_count()` по всем существующим бакетам.
		@note Доступен только в debug-сборке (`_DEBUG`). Линейный обход — не использовать
		на горячем пути; предназначен для отладки и верификации (например, чтобы убедиться,
		что `reset()` реально опустошил все бакеты). */
	size_t debug_total_chunk_count() const
	{
		size_t n = 0;
		for (auto& b : buckets_) n += b->pool.debug_chunk_count();
		return n;
	}

	/**	@brief Число различных бакетов (size_class, align), созданных на данный момент.
		@note Доступен только в debug-сборке (`_DEBUG`). */
	size_t debug_bucket_count() const { return buckets_.size(); }
#endif
};
