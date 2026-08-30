/*	Сравнительные бенчмарки SlabMemoryResource/SlabAllocator против baseline'ов --
	см. docs/BENCHMARKS.md.

	Не часть библиотеки, не привязана ни к какому build-система/framework — как и
	tests/verify_slab_allocator.cpp, собирается вручную. В отличие от verify — БЕЗ
	санитайзеров и БЕЗ -D_DEBUG (замеры скорости под ASan/UBSan/debug-assert'ами не
	показательны), с оптимизацией:

		g++ -std=c++17 -O2 -Wall -Wextra -Iinclude -o /tmp/bench \
		    benchmarks/bench_slab_allocator.cpp src/SlabAllocator.cpp src/SlabMemoryResource.cpp && /tmp/bench

	Запуск без аргументов прогоняет все (сценарий x baseline) комбинации и печатает таблицу
	по throughput. Для замера peak RSS конкретной комбинации (throughput и память меряются
	раздельно, смешивать baseline'ы в одном процессе для памяти бессмысленно) — запустить
	одну комбинацию явно под /usr/bin/time -v или valgrind --massif:

		/tmp/bench fixed_churn slab_memory_resource
		/usr/bin/time -v /tmp/bench fixed_churn slab_memory_resource 2>&1 | grep "Maximum resident"

	Проверка "malloc заменён на jemalloc" (см. docs/BENCHMARKS.md, "Ограничения замеров") —
	тот же бинарник, но с LD_PRELOAD;
	сравнивать баз-лайн malloc/free между двумя запусками:

		/tmp/bench fixed_churn malloc
		LD_PRELOAD=/lib/x86_64-linux-gnu/libjemalloc.so.2 /tmp/bench fixed_churn malloc

	Сценарий rss_spike меряет не пиковый RSS (это уже даёт /usr/bin/time -v для остальных
	сценариев), а RSS процесса в нескольких точках по ходу выполнения -- до аллокаций, на
	пике, сразу после освобождения всех блоков и после явного bulk-release/reset у тех
	baseline'ов, у кого он есть. Снимается изнутри процесса через /proc/self/status
	(VmRSS:) -- внешний /usr/bin/time -v этого не умеет, он даёт только исторический
	максимум, а не текущее значение после освобождения:

		/tmp/bench rss_spike malloc
		/tmp/bench rss_spike slab_memory_resource

	Оговорка по точности: там, где операции таймятся поштучно (см. run_fixed_churn), это
	неизбежно включает накладные расходы самого вызова std::chrono::steady_clock::now()
	(~десятки наносекунд на Linux/vDSO) поверх измеряемой операции — абсолютные цифры для
	очень быстрых операций смещены вверх на этот оффсет, но он одинаков для всех baseline'ов,
	поэтому относительное сравнение (кто быстрее/медленнее) остаётся показательным. */

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory_resource>
#include <random>
#include <string>
#include <vector>

#if defined(__linux__) && defined(__GLIBC__)
	#include <malloc.h>	// malloc_trim
#endif

#include <boost/pool/pool.hpp>

#include "SlabAllocator.h"
#include "SlabMemoryResource.h"

namespace
{

using Clock = std::chrono::steady_clock;

double ns(Clock::duration d)
{
	return std::chrono::duration<double, std::nano>(d).count();
}

// Текущий (не пиковый) RSS процесса -- только /proc/self/status (VmRSS:) умеет это на
// Linux; getrusage()/RUSAGE_SELF даёт исторический максимум (ru_maxrss), который никогда
// не уменьшается и потому не годится для замера "что осталось после освобождения". Чтение
// через stdio, не <fstream> -- меньше собственных скрытых аллокаций вокруг самого замера.
size_t current_rss_kb()
{
	std::FILE* f = std::fopen("/proc/self/status", "r");
	if (!f)
		return 0;
	char line[256];
	size_t kb = 0;
	while (std::fgets(line, sizeof(line), f))
	{
		if (std::sscanf(line, "VmRSS: %zu kB", &kb) == 1)
			break;
	}
	std::fclose(f);
	return kb;
}

// | Baseline-адаптеры: единый интерфейс alloc(bytes)/dealloc(p, bytes) поверх каждого
// кандидата, чтобы сценарии ниже были написаны один раз и прогонялись по всем baseline'ам.

struct MallocBaseline
{
	static constexpr const char* name = "malloc/free";
	void* alloc(size_t bytes) { return ::operator new(bytes); }
	void dealloc(void* p, size_t bytes) { ::operator delete(p, bytes); }
};

struct PoolResourceBaseline
{
	static constexpr const char* name = "pmr::unsynchronized_pool_resource";
	std::pmr::unsynchronized_pool_resource res;
	void* alloc(size_t bytes) { return res.allocate(bytes, alignof(std::max_align_t)); }
	void dealloc(void* p, size_t bytes) { res.deallocate(p, bytes, alignof(std::max_align_t)); }
};

struct MonotonicBaseline
{
	// no-op dealloc по конструкции этого ресурса --
	// корректен только для сценариев, которые это учитывают (см. main()).
	static constexpr const char* name = "pmr::monotonic_buffer_resource";
	std::pmr::monotonic_buffer_resource res;
	void* alloc(size_t bytes) { return res.allocate(bytes, alignof(std::max_align_t)); }
	void dealloc(void*, size_t) {}
};

struct SlabMemoryResourceBaseline
{
	static constexpr const char* name = "SlabMemoryResource";
	SlabMemoryResource res;
	void* alloc(size_t bytes) { return res.allocate(bytes, alignof(std::max_align_t)); }
	void dealloc(void* p, size_t bytes) { res.deallocate(p, bytes, alignof(std::max_align_t)); }
};

// Baseline'ы ниже привязаны к ОДНОМУ размеру блока при конструировании (как и сам
// SlabAllocator) -- участвуют только в fixed_churn, не в growth/mixed_churn.

struct SlabAllocatorRawBaseline
{
	static constexpr const char* name = "SlabAllocator (raw engine)";
	SlabAllocator pool;
	explicit SlabAllocatorRawBaseline(size_t block_size) : pool(static_cast<std::uint32_t>(block_size)) {}
	void* alloc(size_t) { return pool.allocate(); }
	void dealloc(void* p, size_t) { pool.deallocate(p); }
};

struct BoostPoolBaseline
{
	static constexpr const char* name = "boost::pool<>";
	boost::pool<> pool;
	explicit BoostPoolBaseline(size_t block_size) : pool(block_size) {}
	void* alloc(size_t) { return pool.malloc(); }
	void dealloc(void* p, size_t) { pool.free(p); }
};

// | Сценарий 1: fixed_churn -- стабильный размер блока, чередование allocate/deallocate
// внутри одной "транзакции" (профиль node-контейнера). Три фазы, каждая таймится
// одним блоком (без поштучных std::chrono-вызовов внутри самого горячего цикла churn):
// fill (только allocate), churn (deallocate+allocate пара на итерацию), drain (только
// deallocate). Возвращает ns/op отдельно по каждой фазе.
struct ChurnResult
{
	double fill_ns_per_alloc;
	double churn_ns_per_pair;	// одна итерация churn = один dealloc + один alloc
	double drain_ns_per_dealloc;
};

template <class Baseline>
ChurnResult run_fixed_churn(Baseline& b, size_t block_size, size_t live_count, long long churn_iterations)
{
	std::vector<void*> live;
	live.reserve(live_count);

	auto t0 = Clock::now();
	for (size_t i = 0; i < live_count; ++i)
		live.push_back(b.alloc(block_size));
	auto t1 = Clock::now();

	std::mt19937 rng(12345);
	std::uniform_int_distribution<size_t> pick(0, live_count - 1);
	auto t2 = Clock::now();
	for (long long i = 0; i < churn_iterations; ++i)
	{
		size_t idx = pick(rng);
		b.dealloc(live[idx], block_size);
		live[idx] = b.alloc(block_size);
	}
	auto t3 = Clock::now();

	for (void* p : live)
		b.dealloc(p, block_size);
	auto t4 = Clock::now();

	ChurnResult r;
	r.fill_ns_per_alloc = ns(t1 - t0) / static_cast<double>(live_count);
	r.churn_ns_per_pair = ns(t3 - t2) / static_cast<double>(churn_iterations);
	r.drain_ns_per_dealloc = ns(t4 - t3) / static_cast<double>(live_count);
	return r;
}

// | Сценарий 2: growth -- имитация роста std::vector: каждая следующая аллокация вдвое
// больше предыдущей, старый буфер освобождается сразу после "переезда" на новый (как и
// делает настоящий vector::push_back при реаллокации). Каждый размер запрашивается ровно
// один раз -- переиспользования по построению не будет ни у одного baseline'а; интересна
// не столько скорость (все будут "достаточно быстро"), сколько peak RSS -- мерить отдельным
// запуском под /usr/bin/time -v для каждого baseline'а.
template <class Baseline>
double run_growth(Baseline& b, size_t start_bytes, int doublings)
{
	// memset -- намеренно ВНЕ таймингового окна: нужен, чтобы реально коснуться страниц (для
	// внешнего замера peak RSS через /usr/bin/time -v), но пропускная способность memset не
	// должна маскировать собственно накладные расходы аллокатора в ns/op ниже.
	Clock::duration alloc_time{};
	void* prev = nullptr;
	size_t prev_size = 0;
	size_t size = start_bytes;
	for (int i = 0; i < doublings; ++i)
	{
		auto t0 = Clock::now();
		void* p = b.alloc(size);
		auto t1 = Clock::now();
		alloc_time += (t1 - t0);

		std::memset(p, 0xAB, size);

		if (prev)
		{
			auto t2 = Clock::now();
			b.dealloc(prev, prev_size);
			auto t3 = Clock::now();
			alloc_time += (t3 - t2);
		}
		prev = p;
		prev_size = size;
		size *= 2;
	}
	if (prev)
		b.dealloc(prev, prev_size);
	return ns(alloc_time) / static_cast<double>(doublings);
}

// | Сценарий 3: mixed_churn -- тот же churn, что и fixed_churn, но каждая аллокация берёт
// случайный размер из небольшого набора -- проверка накладных расходов маршрутизации по
// бакетам/size-class'ам под реалистичным многоразмерным профилем (не подходит для
// SlabAllocator/boost::pool<>, которые сами по себе однора змерные -- только для
// byte-generic baseline'ов).
template <class Baseline>
double run_mixed_churn(Baseline& b, const std::vector<size_t>& sizes, size_t live_count, long long churn_iterations)
{
	struct Live { void* p; size_t size; };
	std::vector<Live> live;
	live.reserve(live_count);

	std::mt19937 rng(54321);
	std::uniform_int_distribution<size_t> size_pick(0, sizes.size() - 1);

	for (size_t i = 0; i < live_count; ++i)
	{
		size_t sz = sizes[size_pick(rng)];
		live.push_back({b.alloc(sz), sz});
	}

	std::uniform_int_distribution<size_t> idx_pick(0, live_count - 1);
	auto t0 = Clock::now();
	for (long long i = 0; i < churn_iterations; ++i)
	{
		size_t idx = idx_pick(rng);
		b.dealloc(live[idx].p, live[idx].size);
		size_t sz = sizes[size_pick(rng)];
		live[idx] = {b.alloc(sz), sz};
	}
	auto t1 = Clock::now();

	for (auto& l : live)
		b.dealloc(l.p, l.size);

	return ns(t1 - t0) / static_cast<double>(churn_iterations);
}

// | Сценарий 4: rss_spike -- набрать большой живой набор одного размера (спайк), полностью
// освободить его ОБЫЧНЫМ dealloc() (без какого-либо специального вызова), затем -- отдельной
// точкой -- после явного baseline-специфичного bulk-release. В отличие от остальных
// сценариев тут важна не скорость, а именно то, что происходит с RSS процесса *после*
// освобождения: остаётся ли память резидентной (типичная картина для голого malloc/free
// при фрагментированных мелких блоках) или реально возвращается ОС.
struct RssSnapshot
{
	size_t before;
	size_t peak;
	size_t after_free;
	size_t after_release;	// снимается отдельно вызывающим кодом, здесь -- 0 (не измерено)
};

template <class Baseline>
RssSnapshot run_rss_spike(Baseline& b, size_t block_size, size_t count)
{
	RssSnapshot snap{};
	snap.before = current_rss_kb();

	std::vector<void*> live;
	live.reserve(count);
	for (size_t i = 0; i < count; ++i)
	{
		void* p = b.alloc(block_size);
		std::memset(p, 0xAB, block_size);	// реально коснуться страниц
		live.push_back(p);
	}
	snap.peak = current_rss_kb();

	for (void* p : live)
		b.dealloc(p, block_size);
	live.clear();
	snap.after_free = current_rss_kb();

	return snap;
}

void print_rss(const char* baseline, const RssSnapshot& s, const char* release_label)
{
	std::printf("  %-24s before=%7zu KB   peak=%7zu KB (+%zu)   after_free=%7zu KB (retained above before: %+lld)   after %s=%7zu KB (retained above before: %+lld)\n",
		baseline, s.before, s.peak, s.peak - s.before, s.after_free,
		static_cast<long long>(s.after_free) - static_cast<long long>(s.before),
		release_label, s.after_release,
		static_cast<long long>(s.after_release) - static_cast<long long>(s.before));
}

void print_churn(const char* baseline, const ChurnResult& r)
{
	std::printf("  %-34s fill=%8.1f ns/alloc   churn=%8.1f ns/pair   drain=%8.1f ns/dealloc\n",
		baseline, r.fill_ns_per_alloc, r.churn_ns_per_pair, r.drain_ns_per_dealloc);
}

void print_scalar(const char* baseline, const char* label, double v)
{
	std::printf("  %-34s %s=%8.1f ns/op\n", baseline, label, v);
}

constexpr size_t kBlockSize = 64;		// профиль "8-256 байт", середина диапазона
constexpr size_t kLiveCount = 4000;
constexpr long long kChurnIterations = 500000;
constexpr int kGrowthDoublings = 20;	// 64 Б -> ~64 МБ
const std::vector<size_t> kMixedSizes = {24, 48, 96, 200};
constexpr size_t kRssSpikeCount = 500000;	// block=64 -> ~32 МБ живых данных на пике

void bench_fixed_churn(bool all)
{
	std::printf("=== fixed_churn (block=%zu, live=%zu, iterations=%lld) ===\n", kBlockSize, kLiveCount, kChurnIterations);

	{ MallocBaseline b; print_churn(MallocBaseline::name, run_fixed_churn(b, kBlockSize, kLiveCount, kChurnIterations)); }
	{ PoolResourceBaseline b; print_churn(PoolResourceBaseline::name, run_fixed_churn(b, kBlockSize, kLiveCount, kChurnIterations)); }
	{ SlabAllocatorRawBaseline b(kBlockSize); print_churn(SlabAllocatorRawBaseline::name, run_fixed_churn(b, kBlockSize, kLiveCount, kChurnIterations)); }
	{ SlabMemoryResourceBaseline b; print_churn(SlabMemoryResourceBaseline::name, run_fixed_churn(b, kBlockSize, kLiveCount, kChurnIterations)); }
	{ BoostPoolBaseline b(kBlockSize); print_churn(BoostPoolBaseline::name, run_fixed_churn(b, kBlockSize, kLiveCount, kChurnIterations)); }
	if (all)
	{
		// dealloc -- no-op (см. MonotonicBaseline выше), поэтому drain-фаза run_fixed_churn
		// ничего не измеряет корректно -- отдельно только fill/churn, с явной пометкой.
		MonotonicBaseline b;
		ChurnResult r = run_fixed_churn(b, kBlockSize, kLiveCount, kChurnIterations);
		std::printf("  %-34s fill=%8.1f ns/alloc   churn=%8.1f ns/pair   (dealloc всегда no-op -- растёт неограниченно, см. docs/BENCHMARKS.md)\n",
			MonotonicBaseline::name, r.fill_ns_per_alloc, r.churn_ns_per_pair);
	}
}

void bench_growth(bool all)
{
	std::printf("=== growth (start=%zu, doublings=%d, ~%.0f МБ на пике) ===\n",
		size_t(64), kGrowthDoublings, (64.0 * (1 << kGrowthDoublings)) / (1024 * 1024));

	{ MallocBaseline b; print_scalar(MallocBaseline::name, "growth", run_growth(b, 64, kGrowthDoublings)); }
	{ PoolResourceBaseline b; print_scalar(PoolResourceBaseline::name, "growth", run_growth(b, 64, kGrowthDoublings)); }
	{ SlabMemoryResourceBaseline b; print_scalar(SlabMemoryResourceBaseline::name, "growth", run_growth(b, 64, kGrowthDoublings)); }
	if (all)
	{
		MonotonicBaseline b;
		double v = run_growth(b, 64, kGrowthDoublings);	// dealloc no-op (см. MonotonicBaseline выше)
		print_scalar(MonotonicBaseline::name, "growth", v);
	}
}

void bench_mixed_churn(bool)
{
	std::printf("=== mixed_churn (sizes={24,48,96,200}, live=%zu, iterations=%lld) ===\n", kLiveCount, kChurnIterations);

	{ MallocBaseline b; print_scalar(MallocBaseline::name, "churn", run_mixed_churn(b, kMixedSizes, kLiveCount, kChurnIterations)); }
	{ PoolResourceBaseline b; print_scalar(PoolResourceBaseline::name, "churn", run_mixed_churn(b, kMixedSizes, kLiveCount, kChurnIterations)); }
	{ SlabMemoryResourceBaseline b; print_scalar(SlabMemoryResourceBaseline::name, "churn", run_mixed_churn(b, kMixedSizes, kLiveCount, kChurnIterations)); }
}

}  // namespace

int main(int argc, char** argv)
{
	if (argc >= 3)
	{
		// одиночный запуск одной комбинации -- см. usage-блок вверху файла
		std::string scenario = argv[1];
		std::string baseline = argv[2];

		if (scenario == "fixed_churn")
		{
			ChurnResult r{};
			if (baseline == "malloc") { MallocBaseline b; r = run_fixed_churn(b, kBlockSize, kLiveCount, kChurnIterations); }
			else if (baseline == "pool_resource") { PoolResourceBaseline b; r = run_fixed_churn(b, kBlockSize, kLiveCount, kChurnIterations); }
			else if (baseline == "slab_allocator_raw") { SlabAllocatorRawBaseline b(kBlockSize); r = run_fixed_churn(b, kBlockSize, kLiveCount, kChurnIterations); }
			else if (baseline == "slab_memory_resource") { SlabMemoryResourceBaseline b; r = run_fixed_churn(b, kBlockSize, kLiveCount, kChurnIterations); }
			else if (baseline == "boost_pool") { BoostPoolBaseline b(kBlockSize); r = run_fixed_churn(b, kBlockSize, kLiveCount, kChurnIterations); }
			else { std::fprintf(stderr, "unknown baseline: %s\n", baseline.c_str()); return 1; }
			print_churn(baseline.c_str(), r);
		}
		else if (scenario == "growth")
		{
			double v = 0;
			if (baseline == "malloc") { MallocBaseline b; v = run_growth(b, 64, kGrowthDoublings); }
			else if (baseline == "pool_resource") { PoolResourceBaseline b; v = run_growth(b, 64, kGrowthDoublings); }
			else if (baseline == "monotonic") { MonotonicBaseline b; v = run_growth(b, 64, kGrowthDoublings); }
			else if (baseline == "slab_memory_resource") { SlabMemoryResourceBaseline b; v = run_growth(b, 64, kGrowthDoublings); }
			else { std::fprintf(stderr, "unknown baseline: %s\n", baseline.c_str()); return 1; }
			print_scalar(baseline.c_str(), "growth", v);
		}
		else if (scenario == "mixed_churn")
		{
			double v = 0;
			if (baseline == "malloc") { MallocBaseline b; v = run_mixed_churn(b, kMixedSizes, kLiveCount, kChurnIterations); }
			else if (baseline == "pool_resource") { PoolResourceBaseline b; v = run_mixed_churn(b, kMixedSizes, kLiveCount, kChurnIterations); }
			else if (baseline == "slab_memory_resource") { SlabMemoryResourceBaseline b; v = run_mixed_churn(b, kMixedSizes, kLiveCount, kChurnIterations); }
			else { std::fprintf(stderr, "unknown baseline: %s\n", baseline.c_str()); return 1; }
			print_scalar(baseline.c_str(), "churn", v);
		}
		else if (scenario == "rss_spike")
		{
			// у каждого baseline'а свой способ "явно освободить всё" -- нет общего имени
			// метода across baseline'ов, поэтому не пытаемся абстрагировать через общий
			// интерфейс ради одного вызова; monotonic_buffer_resource не участвует --
			// dealloc() у него в принципе no-op, сценарий для него бессмыслен (см. growth).
			RssSnapshot s{};
			const char* release_label = "release";
			if (baseline == "malloc")
			{
				MallocBaseline b;
				s = run_rss_spike(b, kBlockSize, kRssSpikeCount);
#if defined(__linux__) && defined(__GLIBC__)
				malloc_trim(0);
				release_label = "malloc_trim(0)";
#else
				release_label = "malloc_trim(0) [недоступен на этой платформе, не вызван]";
#endif
				s.after_release = current_rss_kb();
			}
			else if (baseline == "pool_resource")
			{
				PoolResourceBaseline b;
				s = run_rss_spike(b, kBlockSize, kRssSpikeCount);
				b.res.release();
				release_label = "pmr::unsynchronized_pool_resource::release()";
				s.after_release = current_rss_kb();
			}
			else if (baseline == "slab_allocator_raw")
			{
				SlabAllocatorRawBaseline b(kBlockSize);
				s = run_rss_spike(b, kBlockSize, kRssSpikeCount);
				b.pool.reset();
				release_label = "SlabAllocator::reset()";
				s.after_release = current_rss_kb();
			}
			else if (baseline == "slab_memory_resource")
			{
				SlabMemoryResourceBaseline b;
				s = run_rss_spike(b, kBlockSize, kRssSpikeCount);
				b.res.reset();
				release_label = "SlabMemoryResource::reset()";
				s.after_release = current_rss_kb();
			}
			else if (baseline == "boost_pool")
			{
				BoostPoolBaseline b(kBlockSize);
				s = run_rss_spike(b, kBlockSize, kRssSpikeCount);
				b.pool.release_memory();
				release_label = "boost::pool<>::release_memory()";
				s.after_release = current_rss_kb();
			}
			else
			{
				std::fprintf(stderr, "unknown baseline: %s\n", baseline.c_str());
				return 1;
			}
			print_rss(baseline.c_str(), s, release_label);
		}
		else
		{
			std::fprintf(stderr, "unknown scenario: %s\n", scenario.c_str());
			return 1;
		}
		return 0;
	}

	bench_fixed_churn(/*all=*/true);
	bench_growth(/*all=*/true);
	bench_mixed_churn(/*all=*/true);
	return 0;
}
