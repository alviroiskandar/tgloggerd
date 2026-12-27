// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Copyright (C) 2026 Alviro Iskandar Setiawan <alviro.iskandar@gnuweeb.org>
 */
#ifndef TGLOGGERD__WEBHOOK_LANES_HPP
#define TGLOGGERD__WEBHOOK_LANES_HPP

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "helpers/log.h"

namespace tgloggerd {

/* What a lane's job has to say after a run. */
struct LaneResult {
	bool	limited = false;    /* rate limited: run the job again later */
	bool	global = false;     /* the limit covers every lane */
	double	retry_after = 0.0;  /* seconds; 0 = the server did not say */
};

/*
 * One FIFO queue (a lane) per webhook, served by a few shared threads.
 *
 * The jobs of a lane run one at a time in the order they were posted. A job
 * that reports a rate limit stays at the head of its lane and runs again
 * once the wait is over, however often that takes, so nothing behind it
 * overtakes it. The wait holds only that lane, not a thread, so the other
 * lanes keep going (unless the limit is global). A job therefore has to
 * remember what it has already done.
 *
 * post() never blocks: a lane that is full refuses the job.
 */
class WebhookLanes {
public:
	using Job = std::function<LaneResult(void)>;

	/*
	 * threads: number of worker threads (clamped up to 1).
	 * cap:     maximum jobs in one lane; 0 means unbounded.
	 * l:       logger; lanes are never named in it, as a webhook's URL
	 *          is a secret.
	 */
	WebhookLanes(size_t threads, size_t cap, log_hd_t *l);
	~WebhookLanes(void);

	WebhookLanes(const WebhookLanes &) = delete;
	WebhookLanes &operator=(const WebhookLanes &) = delete;

	/*
	 * Queue a job in the lane of @key. @what names the job in the log.
	 * False when it was refused: the lane is full (unless @force), or
	 * shutdown() was called.
	 */
	bool post(const std::string &key, std::string what, Job job,
		  bool force = false);

	/* Run nothing until resume(); jobs can be posted. */
	void hold(void);

	struct Item {
		std::string	key;
		std::string	what;
		Job		job;
	};
	/* End hold(), with @first in front of what was posted meanwhile. The
	 * cap does not apply to them. */
	void resume(std::vector<Item> first);

	/* Jobs not finished yet, over all lanes. */
	size_t size(void);

	/*
	 * Stop accepting jobs, go on with the queued ones for at most @grace
	 * (not at all while held), then drop the rest (logged) and join the
	 * threads. A job that is running when @grace ends is waited for.
	 * Returns how many jobs were dropped. Idempotent.
	 */
	size_t shutdown(std::chrono::milliseconds grace);

private:
	using Clock = std::chrono::steady_clock;

	struct Entry {
		std::string	what;
		Job		job;
	};
	struct Lane {
		std::deque<Entry>	q;
		Clock::time_point	not_before{};
		uint64_t		served = 0;  /* when it last ran */
		unsigned		unhinted = 0; /* limits in a row that
						       * gave no time */
		bool			busy = false;
	};

	void run(void);
	std::chrono::milliseconds wait_of(Lane &lane, const LaneResult &r);
	size_t drop_queued_locked(void);

	size_t				cap_;
	log_hd_t			*l_;
	std::mutex			mtx_;
	std::condition_variable		work_cv_;   /* workers */
	std::condition_variable		empty_cv_;  /* shutdown() */
	/* A lane exists only while it has a job. */
	std::map<std::string, Lane>	lanes_;
	Clock::time_point		all_not_before_{};
	uint64_t			turn_ = 0;
	size_t				dropped_ = 0;
	bool				draining_ = false;
	bool				stop_ = false;
	bool				held_ = false;
	std::vector<std::thread>	threads_;
};

} /* namespace tgloggerd */

#endif /* #ifndef TGLOGGERD__WEBHOOK_LANES_HPP */
