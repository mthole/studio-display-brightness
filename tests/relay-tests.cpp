#include "logic.h"
#include <cstdio>

#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "line %d: %s\\n", __LINE__, #expr); return 1; } } while (0)

int main() {
	using namespace logic;
	for (int pct = 0; pct <= 100; ++pct) {
		auto raw = fromPercent(pct, 400, 60000);
		CHECK(raw == 400UL + 596UL * pct);
		CHECK(toPercent(raw, 400, 60000) == pct);
	}
	CHECK(toPercent(0, 400, 60000) == 0 && toPercent(65000, 400, 60000) == 100);
	CHECK(fromPercent(-1, 400, 60000) == 400 && fromPercent(101, 400, 60000) == 60000);
	CHECK(toPercent(698, 400, 60000) == 1 && toPercent(697, 400, 60000) == 0);

	int n = -1;
	for (auto bad : {L"", L" ", L" 42", L"42 ", L"+1", L"-0", L"12.0", L"0x10", L"101", L"1%", L"4294967296"})
		CHECK(!number(bad, 100, n));
	CHECK(number(L"000", 100, n) && n == 0);
	CHECK(number(L"100", 100, n) && n == 100);
	CHECK(number(L"300", 300, n) && n == 300 && !number(L"301", 300, n));

	CHECK(current(42, 42, true, 3, 3));
	CHECK(!current(42, 42, true, 3, 4));   // resume
	CHECK(!current(42, 42, false, 3, 3));
	CHECK(!current(-1, 42, true, 3, 3));   // failed write

	CHECK(acceptRead(3, 3, 7, 7, false));
	CHECK(!acceptRead(3, 4, 7, 7, false));
	CHECK(!acceptRead(3, 3, 7, 8, false));
	CHECK(!acceptRead(3, 3, 7, 7, true));

	Plan p;
	p.request(42, 1000);
	CHECK(p.observe(32, 1010) == -1);
	CHECK(p.observe(42, 1140) == 32);
	CHECK(p.expire(1289) == -1 && p.expire(1290) == 42 && p.expire(1291) == -1);

	p = {};
	CHECK(p.observe(32, 2000) == -1);
	CHECK(p.observe(22, 2140) == 32);
	CHECK(p.observe(12, 2280) == 22);
	p.request(12, 2430);
	p.request(12, 2431);
	CHECK(p.expire(2500) == -1);

	// A newer request wins the wait before its plan callback.
	p.observe(32, 3000);
	p.request(42, 3150);
	CHECK(p.observe(42, 3140) == -1 && p.pending == -1);
	p.observe(52, 3200);
	p.request(32, 3210);   // unrelated late request
	CHECK(p.expire(3350) == 52);
	CHECK(!sameChange(42, 4000, 42, 4151) && sameChange(42, 4150, 42, 4000));
	std::puts("Relay tests passed.");
}
