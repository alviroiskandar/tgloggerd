// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Copyright (C) 2026 Alviro Iskandar Setiawan <alviro.iskandar@gnuweeb.org>
 */
/*
 * discord_journal_test -- which jobs DiscordJournal stores and when it
 * forgets them, over a table in memory that can be slow or fail.
 */
#include <tgloggerd/DiscordJournal.hpp>

#include <cstdio>
#include <stdexcept>

using namespace tgloggerd;
using std::chrono::milliseconds;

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

struct Table {
	std::mutex			m;
	std::condition_variable		cv;
	std::map<uint64_t, DiscordJob>	rows;
	uint64_t			next = 1;
	int				inserts = 0;	/* started */
	int				fail = 0;	/* calls to refuse */
	bool				block = false;	/* inserts wait */

	void refuse_locked(void)
	{
		if (fail > 0) {
			fail--;
			throw std::runtime_error("refused by the test");
		}
	}

	DiscordJournal::Store store(void)
	{
		return {
			[this] {
				std::lock_guard<std::mutex> lk(m);
				refuse_locked();
				std::vector<DiscordJob> out;
				for (const auto &r : rows)
					out.push_back(r.second);
				return out;
			},
			[this](std::vector<DiscordJob> &jobs) {
				std::unique_lock<std::mutex> lk(m);
				inserts++;
				cv.notify_all();
				cv.wait(lk, [this] { return !block; });
				refuse_locked();
				for (auto &j : jobs) {
					j.id = next++;
					rows[j.id] = j;
				}
			},
			[this](uint64_t id) {
				std::lock_guard<std::mutex> lk(m);
				refuse_locked();
				rows.at(id).preview_done = true;
			},
			[this](uint64_t id) {
				std::lock_guard<std::mutex> lk(m);
				refuse_locked();
				rows.erase(id);
			},
		};
	}

	/* The payloads in id order, "!" after one whose preview is sent. */
	std::string str(void)
	{
		std::lock_guard<std::mutex> lk(m);
		std::string s;
		for (const auto &r : rows)
			s += r.second.payload +
			     (r.second.preview_done ? "! " : " ");
		return s;
	}
	void set(int f, bool b)
	{
		std::lock_guard<std::mutex> lk(m);
		fail = f;
		block = b;
		cv.notify_all();
	}
	bool inserting(int n)
	{
		std::unique_lock<std::mutex> lk(m);
		return cv.wait_for(lk, std::chrono::seconds(5),
				   [&] { return inserts >= n; });
	}
};

static DiscordJournal::Ref job(const char *url, const char *name)
{
	DiscordJob j;
	j.webhook_url = url;
	j.op = "text";
	j.payload = name;
	return DiscordJournal::entry(std::move(j));
}

static bool becomes(Table &t, const std::string &want)
{
	for (int i = 0; i < 1000; i++) {
		if (t.str() == want)
			return true;
		std::this_thread::sleep_for(milliseconds(5));
	}
	printf("  table: %s\n  expected: %s\n", t.str().c_str(), want.c_str());
	return false;
}

int main(void)
{
	log_hd_t *log = pr_create_from_fp(stdout, PR_LOG_WARNING, false);
	auto none = [](std::vector<DiscordJournal::Ref>) {};

	printf("jobs that finish soon:\n");
	{
		Table t;
		DiscordJournal j(t.store(), log, milliseconds(200));
		j.start(none);
		for (int i = 0; i < 20; i++) {
			auto e = job("a", "x");
			if (i % 2)
				j.ended(e); /* it can run before add() */
			j.add(e);
			j.ended(e);
		}
		std::this_thread::sleep_for(milliseconds(400));
		CHECK(j.stop() == 0 && t.inserts == 0, "are never stored");
	}

	printf("jobs that wait:\n");
	{
		Table t;
		DiscordJournal j(t.store(), log, milliseconds(100));
		j.start(none);
		auto a1 = job("a", "a1"), a2 = job("a", "a2");
		auto b1 = job("b", "b1");
		j.add(a1);
		CHECK(t.str().empty() && becomes(t, "a1 "),
		      "are stored after the delay");
		j.previewDone(a1);
		CHECK(becomes(t, "a1! "), "a sent preview is noted");
		j.previewDone(a2);
		j.add(a2);
		CHECK(becomes(t, "a1! a2! "),
		      "also when it came before the job was stored");
		j.ended(a1);
		j.add(b1);
		j.ended(b1);
		CHECK(becomes(t, "a2! "), "a finished one is forgotten");
		j.add(job("b", "b2"));
		CHECK(j.stop() == 0 && t.str() == "a2! b2 ",
		      "a stop stores the rest without the delay");
	}

	printf("behind a stored job:\n");
	{
		Table t;
		t.rows[t.next] = DiscordJob{ t.next, "a", "text", 0, 0, false,
					     "old" };
		t.next++;
		DiscordJournal j(t.store(), log, milliseconds(60000));
		std::vector<DiscordJournal::Ref> got;
		j.start([&](std::vector<DiscordJournal::Ref> r) { got = r; });
		auto a1 = job("a", "a1");
		j.add(job("b", "b1"));
		j.add(a1);
		CHECK(becomes(t, "old a1 "),
		      "one of the same webhook is stored at once");
		CHECK(got.size() == 1 && got[0]->job.payload == "old",
		      "the stored one was handed over");
		j.ended(got[0]);
		j.ended(a1);
		CHECK(becomes(t, ""), "both are forgotten when they end");
		j.add(job("a", "a2"));
		std::this_thread::sleep_for(milliseconds(100));
		CHECK(t.str().empty(), "the delay is back after that");
	}

	printf("a job that ends while it is being stored:\n");
	{
		Table t;
		t.block = true;
		DiscordJournal j(t.store(), log, milliseconds(0));
		j.start(none);
		auto a1 = job("a", "a1"), a2 = job("a", "a2");
		j.add(a1);
		CHECK(t.inserting(1), "(its insert is under way)");
		j.add(a2);
		j.ended(a1);
		t.set(0, false);
		CHECK(becomes(t, "a2 "), "leaves no row behind");
		j.ended(a2);
		CHECK(j.stop() == 0 && t.str().empty(),
		      "nor does one that ends right before a stop");
	}

	printf("a table that refuses:\n");
	{
		Table t;
		t.rows[t.next] = DiscordJob{ t.next, "a", "text", 0, 0, false,
					     "old" };
		t.next++;
		t.fail = 1;
		DiscordJournal j(t.store(), log, milliseconds(0));
		std::vector<DiscordJournal::Ref> got;
		j.start([&](std::vector<DiscordJournal::Ref> r) { got = r; });
		auto a1 = job("a", "a1");
		j.add(a1);
		std::this_thread::sleep_for(milliseconds(300));
		CHECK(t.inserts == 0, "nothing is stored before the load");
		CHECK(becomes(t, "old a1 ") && got.size() == 1,
		      "the load is tried again");
		t.set(2, false);
		j.ended(a1);
		j.add(job("a", "a2"));
		CHECK(becomes(t, "old a2 "), "and so is a write");
		t.set(1000, false);
		j.add(job("a", "a3"));
		CHECK(j.stop() == 1 && t.str() == "old a2 ",
		      "a stop gives up and counts what is lost");
	}

	pr_free(log);
	if (g_failures) {
		printf("%d check(s) failed\n", g_failures);
		return 1;
	}
	printf("all checks passed\n");
	return 0;
}
