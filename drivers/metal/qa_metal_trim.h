// iOS QA branch only. Attach timings to the next unlabelled render encoder.
// All counters belong to the calling thread. Never retain any Metal object.
#pragma once

#if defined(IOS_ENABLED)
#include <cstdint>
#include <cstdio>
#include <time.h>

namespace QAMetal {
struct Totals {
	uint32_t calls = 0;
	uint32_t forced = 0;
	uint32_t evicted = 0;
	uint32_t heaps = 0;
	uint64_t bytes = 0;
	uint64_t trim_wall = 0;
	uint64_t trim_cpu = 0;
	uint64_t releases = 0;
	uint64_t slowest = 0;
	uint64_t slowest_length = 0;
	uint32_t slowest_pool = 0;
	uint32_t late_hits = 0;
	uint32_t held = 0;
	uint32_t held_bytes = 0;
	uint32_t max_hit_age = 0;
};
inline thread_local Totals totals;
inline thread_local uint32_t sequence = 0;
inline uint64_t wall() {
	return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}
inline uint64_t cpu() {
	return clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
}
struct Trim {
	const uint64_t start = wall();
	const uint64_t on_cpu = cpu();
	explicit Trim(bool p_force) {
		totals.calls++;
		totals.forced += p_force;
	}
	~Trim() {
		totals.trim_cpu += cpu() - on_cpu;
		totals.trim_wall += wall() - start;
	}
};
inline void released(uint64_t p_ns, uint64_t p_length, uint32_t p_pool) {
	totals.evicted++;
	totals.releases += p_ns;
	totals.bytes += p_length;
	if (p_ns > totals.slowest) {
		totals.slowest = p_ns;
		totals.slowest_pool = p_pool;
		totals.slowest_length = p_length;
	}
}
inline void consume(char (&r_label)[144]) {
	const Totals t = totals;
	totals = {};
	auto us = [](uint64_t p_ns) { return static_cast<unsigned long long>((p_ns + 500) / 1000); };
	std::snprintf(r_label, sizeof(r_label), "QA3/%u/%u/%u/%u/%u/%llu/%llu/%llu/%llu/%llu/%u/%llu/%u/%u/%u/%u",
			++sequence, t.calls, t.forced, t.evicted, t.heaps, (unsigned long long)t.bytes,
			us(t.trim_wall), us(t.trim_cpu), us(t.releases), us(t.slowest), t.slowest_pool,
			(unsigned long long)t.slowest_length, t.late_hits, t.held, t.held_bytes, t.max_hit_age);
}
} // namespace QAMetal
#endif
