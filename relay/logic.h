#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace logic {

// Windows speaks percent; the panel's range is linear, so percent -> raw -> percent is exact.
inline int toPercent(unsigned long raw, unsigned long low, unsigned long high) {
	if (high <= low || raw <= low) return 0;
	double p = (double)(raw - low) * 100.0 / (double)(high - low);
	return (int)std::lround(std::clamp(p, 0.0, 100.0));
}
inline unsigned long fromPercent(int pct, unsigned long low, unsigned long high) {
	pct = std::clamp(pct, 0, 100);
	return low + (unsigned long)std::llround((double)(high - low) * pct / 100.0);
}

constexpr bool number(const wchar_t *s, int limit, int &n) {
	if (!*s) return false;
	n = 0;
	for (; *s; ++s) {
		if (*s < L'0' || *s > L'9') return false;
		n = n * 10 + (*s - L'0');
		if (n > limit) return false;
	}
	return true;
}

static_assert([] {
	int n = 0;
	return number(L"0", 100, n) && n == 0 && number(L"100", 100, n) && n == 100 &&
	       !number(L"101", 100, n) && !number(L"-1", 100, n) && !number(L"nonsense", 100, n) &&
	       !number(L"", 100, n) && !number(L"1%", 100, n) && !number(L"4294967296", 300, n);
}());

// How long a plan change waits for the service to act on it before the relay applies it.
// The service normally follows within 100 ms; a held MX Keys key repeats about every 140 ms.
constexpr std::uint64_t kPlanGraceMs = 150;

// The driver event can win the wait even when the plan callback ran first.
constexpr bool sameChange(long pct, std::uint64_t tick, long request, std::uint64_t when) {
	return pct == request && (tick >= when ? tick - when : when - tick) <= kPlanGraceMs;
}
static_assert(sameChange(42, 1000, 42, 1150) && sameChange(42, 1150, 42, 1000));
static_assert(!sameChange(42, 1000, 32, 1010) && !sameChange(42, 1000, 42, 1151));

constexpr bool current(int level, int pct, bool watching, unsigned saved, unsigned epoch) {
	return watching && saved == epoch && level == pct;
}

constexpr bool acceptRead(unsigned epoch, unsigned resume, unsigned generation, unsigned latest, bool requestReady) {
	return epoch == resume && generation == latest && !requestReady;
}

// Only the most recent request can satisfy a plan callback. An older matching
// request before an intervening step must not swallow a reversal.
struct Plan {
	long last = -1, pending = -1;
	std::uint64_t requested = 0, due = 0;

	void request(long pct, std::uint64_t tick) {
		last = pct;
		requested = tick;
		if (pending >= 0 && sameChange(pending, due - kPlanGraceMs, pct, tick)) pending = -1;
	}

	// Return a skipped intermediate level to apply immediately on a held key.
	long observe(long pct, std::uint64_t tick) {
		if (sameChange(pct, tick, last, requested) &&
		    (pending < 0 || requested >= due - kPlanGraceMs)) {
			pending = -1;
			return -1;
		}
		long skipped = pending == pct ? -1 : pending;
		pending = pct;
		due = tick + kPlanGraceMs;
		return skipped;
	}

	long expire(std::uint64_t now) {
		if (now < due) return -1;
		long pct = pending;
		pending = -1;
		return pct;
	}
};

} // namespace logic
