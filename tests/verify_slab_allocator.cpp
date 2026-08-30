/*	Автономная программа проверки SlabAllocator/SlabMemoryResource.

	Не часть библиотеки и не привязана ни к какому build-система/test-framework — собирается
	вручную, например:

		g++ -std=c++17 -D_DEBUG -Wall -Wextra -fsanitize=address,undefined \
			-o /tmp/verify verify_slab_allocator.cpp SlabAllocator.cpp SlabMemoryResource.cpp && /tmp/verify

	Компилировать обязательно с -D_DEBUG: debug_chunk_count()/debug_total_chunk_count() доступны
	только в debug-сборке (см. SlabAllocator.h/SlabMemoryResource.h). При падении любого assert()
	программа завершится с abort(); при успехе печатает "OK" и возвращает 0. */

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <list>
#include <map>
#include <random>
#include <string>
#include <type_traits>
#include <unordered_set>
#include <vector>

#include "SlabAllocator.h"
#include "SlabMemoryResource.h"

namespace
{

// | 1. Регрессия на баг "невидимого частично освобождённого чанка": освобождение блока в
// полностью занятом чанке, который в этот момент НЕ является near_chunk_ (текущая голова
// ещё не пуста), должно немедленно сделать этот чанк снова доступным для allocate().
void test_bugfix_regression()
{
	std::printf("test_bugfix_regression...\n");

	SlabAllocator sa(400);  // < 512: избегаем ASSERT(false, "not effective for big blocks")
	sa.set_size_per_chunk(16 * 1024);
	sa.set_max_size_per_chunk(16 * 1024);  // фиксируем размер чанка -> все чанки одной ёмкости

	assert(sa.debug_chunk_count() == 1);

	// заполняем самый первый чанк (A) полностью, набирая указатели, пока chunk count не
	// увеличится до 2 -- указатель, на котором count вырос, уже принадлежит новому чанку (B)
	std::vector<void*> chunkA;
	void* b1 = nullptr;
	for (;;)
	{
		void* p = sa.allocate();
		assert(p);
		if (sa.debug_chunk_count() == 2)
		{
			b1 = p;
			break;
		}
		chunkA.push_back(p);
	}
	assert(!chunkA.empty());
	assert(b1 != nullptr);
	(void)b1;

	// сейчас near_chunk_ == B (голова, есть свободные блоки), A -- хвост, полностью занят.
	assert(sa.debug_chunk_count() == 2);

	// освобождаем ровно один блок из A (полностью занятого, но НЕ головного чанка)
	void* freed = chunkA.back();
	chunkA.pop_back();
	sa.deallocate(freed);

	// A должен быть немедленно промоутирован в голову списка, и следующий
	// allocate() обязан переиспользовать just-freed адрес (free-list LIFO), а не брать
	// новый блок из всё ещё открытого B, и уж тем более не создавать третий чанк
	void* reused = sa.allocate();
	assert(reused == freed);
	assert(sa.debug_chunk_count() == 2);  // чанк не должен был вырасти

	// приводим пул в порядок для следующего теста
	sa.deallocate(reused);
	for (void* p : chunkA) sa.deallocate(p);
	sa.deallocate(b1);

	std::printf("  OK\n");
}

// | 2. Живучесть/уникальность блоков под randomized churn: ни один allocate() не должен
// вернуть адрес, который уже считается "живым", и каждый deallocate() должен освобождать
// реально живой блок -- ловит порчу free-list из-за неверной перелинковки near_chunk_/tail_.
void test_liveness_churn()
{
	std::printf("test_liveness_churn...\n");

	SlabAllocator sa(40);
	sa.set_size_per_chunk(16 * 1024);

	std::vector<void*> live_vec;
	std::unordered_set<void*> live_set;
	std::mt19937 rng(12345);  // фиксированный seed -> детерминированный прогон
	std::uniform_int_distribution<int> coin(0, 99);

	const int iterations = 200000;
	for (int i = 0; i < iterations; ++i)
	{
		// с ростом live-набора чуть повышаем шанс free, чтобы пул реально дренировался и
		// чанки успевали полностью освобождаться и переиспользоваться, а не только расти
		int alloc_chance = live_vec.size() < 2000 ? 70 : 30;
		if (coin(rng) < alloc_chance || live_vec.empty())
		{
			void* p = sa.allocate();
			assert(p != nullptr);
			assert(live_set.find(p) == live_set.end());  // не должен совпадать с живым блоком
			live_set.insert(p);
			live_vec.push_back(p);
		}
		else
		{
			std::uniform_int_distribution<size_t> pick(0, live_vec.size() - 1);
			size_t idx = pick(rng);
			void* p = live_vec[idx];
			assert(live_set.erase(p) == 1);  // действительно был живым
			live_vec[idx] = live_vec.back();
			live_vec.pop_back();
			sa.deallocate(p);
		}
	}

	for (void* p : live_vec) sa.deallocate(p);

	std::printf("  OK (%d iterations, peak live blocks tracked)\n", iterations);
}

// | 3. Контракт reset(): после освобождения всех блоков reset() обязан схлопнуть пул до
// нуля чанков, а первый следующий allocate() -- лениво создать чанк заново и вернуть
// рабочую память.
void test_reset()
{
	std::printf("test_reset...\n");

	SlabAllocator sa(64);
	sa.set_size_per_chunk(16 * 1024);

	std::vector<void*> batch;
	for (int i = 0; i < 500; ++i)
	{
		void* p = sa.allocate();
		assert(p);
		batch.push_back(p);
	}
	assert(sa.debug_chunk_count() >= 1);

	for (void* p : batch) sa.deallocate(p);
	batch.clear();

	sa.reset();
	assert(sa.debug_chunk_count() == 0);

	void* p = sa.allocate();
	assert(p != nullptr);
	assert(sa.debug_chunk_count() == 1);
	*(static_cast<std::uint8_t*>(p)) = 0x42;  // память реально доступна для записи
	sa.deallocate(p);

	std::printf("  OK\n");
}

// | 4. SlabMemoryResource с реальными std::pmr-контейнерами -- node-based (list/map) И
// не-node. Главная проверка -- именно то, что было недостижимо до Варианта A: 
// SlabMemoryResource::reset(), вызванный на ТОМ ЖЕ объекте, на который указывают контейнеры, 
// реально опустошает их память. 
// Ребиндинг std::pmr-контейнеров на implementation-defined узловой тип меняет только byte-размер
// запроса (bytes/alignment в do_allocate), а не сам ресурс -- в отличие от
// SlabNodeAllocator<T>, где ребиндинг подменял используемый пул на другую инстанциацию
// шаблона.
void test_pmr_containers()
{
	std::printf("test_pmr_containers...\n");

	SlabMemoryResource res;

	// node-based: list/map -- прежний профиль SlabNodeAllocator<T>
	{
		std::pmr::list<int> lst{&res};
		for (int i = 0; i < 2000; ++i) lst.push_back(i);
		long sum = 0;
		for (int v : lst) sum += v;
		assert(sum == 1999L * 2000L / 2L);

		std::pmr::map<int, int> m{&res};
		for (int i = 0; i < 500; ++i) m[i] = i * 2;
		assert(m.size() == 500);
		assert(m[123] == 246);
	}  // деструкторы освобождают все узлы обратно в SlabMemoryResource

	// не-node: vector/string -- SlabNodeAllocator<T>::allocate(n) бросал бы bad_alloc при
	// n != 1, здесь работает, т.к. SlabMemoryResource не гарантирует непрерывность через
	// SlabAllocator, а просто маршрутизирует байтовый запрос в подходящий bucket/fallback
	{
		std::pmr::vector<int> v{&res};
		for (int i = 0; i < 100; ++i) v.push_back(i);
		assert(v.size() == 100);
		assert(v[50] == 50);

		std::pmr::string s{&res};
		s = "hello, slab memory resource";
		assert(s == "hello, slab memory resource");
	}

#ifdef _DEBUG
	// главная проверка: reset() реально достаёт до пула, которым пользовались контейнеры
	// выше -- к этому моменту все они уже уничтожены (жёсткий контракт reset() соблюдён),
	// но их бакеты остались "прогретыми" (SlabAllocator держит один тёплый чанк на bucket)
	assert(res.debug_total_chunk_count() > 0);
	res.reset();
	assert(res.debug_total_chunk_count() == 0);
#else
	res.reset();
#endif

	// пул продолжает нормально работать после reset()
	std::pmr::list<int> lst2{&res};
	lst2.push_back(42);
	assert(lst2.front() == 42);

	std::printf("  OK (list/map/vector/string smoke-test passed; reset() reaches the real pool)\n");
}

// | 5. Выравнивание: при непустом align каждый выданный блок обязан быть кратен align.
void test_alignment()
{
	std::printf("test_alignment...\n");

	const std::uint32_t align = 64;
	SlabAllocator sa(48, align);

	std::vector<void*> ptrs;
	for (int i = 0; i < 2000; ++i)
	{
		void* p = sa.allocate();
		assert(p != nullptr);
		assert(reinterpret_cast<std::uintptr_t>(p) % align == 0);
		ptrs.push_back(p);
	}
	for (void* p : ptrs) sa.deallocate(p);

	std::printf("  OK\n");
}

}  // namespace

int main()
{
	test_bugfix_regression();
	test_liveness_churn();
	test_reset();
	test_pmr_containers();
	test_alignment();

	std::printf("OK\n");
	return 0;
}
