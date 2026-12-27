// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Copyright (C) 2026 Alviro Iskandar Setiawan <alviro.iskandar@gnuweeb.org>
 */
/*
 * webhook_lanes_test -- the queue per webhook (WebhookLanes.hpp): order,
 * waiting out a rate limit without a thread, a full lane, the stop.
 */
#include <tgloggerd/WebhookLanes.hpp>

#include <atomic>
#include <cstdio>
#include <stdexcept>

using namespace tgloggerd;
using std::chrono::milliseconds;
using Clock = std::chrono::steady_clock;

static int g_failures;

#define CHECK(cond, what)                                                     \
	do {                                                                  \
		if (!(cond)) {                                                \
			printf("  FAIL: %s\n", (what));                       \
			g_failures++;                                         \
		} else {                                                      \
			printf("  ok:   %s\n", (what));                       \
		}                                                             \
	} while (0)

struct Trace {
	std::mutex	m;
	std::string	s;
	void add(const std::string &x)
	{
		std::lock_guard<std::mutex> lk(m);
		s += x;
	}
	std::string get(void)
	{
		std::lock_guard<std::mutex> lk(m);
		return s;
	}
};

static bool wait_empty(WebhookLanes &l)
{
	for (int i = 0; i < 1000 && l.size(); i++)
		std::this_thread::sleep_for(milliseconds(5));
	return l.size() == 0;
}

static long long ms_since(Clock::time_point t)
{
	return std::chrono::duration_cast<milliseconds>(Clock::now() - t)
		.count();
}

int main(void)
{
	log_hd_t *log = pr_create_from_fp(stdout, PR_LOG_WARNING, false);

	printf("a rate limited job:\n");
	{
		WebhookLanes l(1, 0, log);
		Trace t;
		int left = 7;
		l.post("a", "a1", [&] {
			if (left-- > 0)
				return LaneResult{ true, false, 0.01 };
			t.add("a1 ");
			return LaneResult{};
		});
		l.post("a", "a2", [&] { t.add("a2 "); return LaneResult{}; });
		l.post("b", "b1", [&] { t.add("b1 "); return LaneResult{}; });
		CHECK(wait_empty(l), "gets through after more than four tries");
		CHECK(t.get() == "b1 a1 a2 ",
		      "holds its own lane, in order, and not the only thread");
	}

	printf("a global limit:\n");
	{
		WebhookLanes l(2, 0, log);
		Clock::time_point at{};
		const auto t0 = Clock::now();
		std::atomic<bool> hit{ false };
		l.post("a", "a1", [&, first = true]() mutable {
			const bool f = first;
			first = false;
			hit = true;
			return LaneResult{ f, true, f ? 0.3 : 0.0 };
		});
		while (!hit)
			std::this_thread::sleep_for(milliseconds(1));
		std::this_thread::sleep_for(milliseconds(50));
		l.post("b", "b1", [&] { at = Clock::now(); return LaneResult{}; });
		wait_empty(l);
		CHECK(at - t0 >= milliseconds(300), "holds the other lanes too");
	}

	printf("no hint how long:\n");
	{
		WebhookLanes l(1, 0, log);
		const auto t0 = Clock::now();
		int left = 2;
		l.post("a", "a1", [&] { return LaneResult{ left-- > 0, false, 0 }; });
		wait_empty(l);
		CHECK(ms_since(t0) >= 3000, "waits 1 s, then 2 s");
	}

	printf("a full lane:\n");
	{
		WebhookLanes l(1, 2, log);
		auto held = [] { return LaneResult{ true, false, 60 }; };
		CHECK(l.post("a", "a1", held) && l.post("a", "a2", held),
		      "takes jobs up to its cap");
		const auto t0 = Clock::now();
		CHECK(!l.post("a", "a3", held) && ms_since(t0) < 1000,
		      "refuses the next one without blocking");
		CHECK(l.post("b", "b1", held), "another lane still has room");
		CHECK(l.post("a", "a4", held, true), "a forced job is taken");
		CHECK(l.shutdown(milliseconds(100)) == 4 && ms_since(t0) < 2000,
		      "a stop gives up after its bound and counts the dropped");
		CHECK(!l.post("a", "a5", held) && l.size() == 0,
		      "nothing is taken after it");
	}

	printf("a stop with jobs that can run:\n");
	{
		WebhookLanes l(2, 0, log);
		Trace t;
		for (int i = 0; i < 5; i++)
			l.post("a", "a", [&, i] {
				std::this_thread::sleep_for(milliseconds(10));
				t.add(std::to_string(i));
				return LaneResult{};
			});
		const auto t0 = Clock::now();
		CHECK(l.shutdown(milliseconds(20000)) == 0 &&
		      t.get() == "01234" && ms_since(t0) < 5000,
		      "runs them all, in order, and does not sit out its bound");
	}

	printf("held lanes:\n");
	{
		WebhookLanes l(2, 1, log);
		Trace t;
		auto job = [&t](const char *s) {
			return [&t, s] { t.add(s); return LaneResult{}; };
		};
		l.hold();
		l.post("a", "a3", job("3"));
		std::this_thread::sleep_for(milliseconds(50));
		CHECK(t.get().empty() && l.size() == 1, "run nothing");
		l.resume({ { "a", "a1", job("1") }, { "a", "a2", job("2") } });
		CHECK(wait_empty(l) && t.get() == "123",
		      "go on with the resumed jobs first, past the cap");
		l.hold();
		l.post("a", "a4", job("4"));
		const auto t0 = Clock::now();
		CHECK(l.shutdown(milliseconds(5000)) == 1 &&
		      ms_since(t0) < 2000 && t.get() == "123",
		      "do not wait or run at a stop");
	}

	printf("a job that throws:\n");
	{
		WebhookLanes l(1, 0, log);
		Trace t;
		l.post("a", "a1", []() -> LaneResult {
			throw std::runtime_error("expected by the test");
		});
		l.post("a", "a2", [&] { t.add("a2"); return LaneResult{}; });
		wait_empty(l);
		CHECK(t.get() == "a2", "is dropped, and the lane goes on");
	}

	pr_free(log);
	if (g_failures) {
		printf("%d check(s) failed\n", g_failures);
		return 1;
	}
	printf("all checks passed\n");
	return 0;
}
