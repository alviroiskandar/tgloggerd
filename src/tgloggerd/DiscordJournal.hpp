// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Copyright (C) 2026 Alviro Iskandar Setiawan <alviro.iskandar@gnuweeb.org>
 */
#ifndef TGLOGGERD__DISCORD_JOURNAL_HPP
#define TGLOGGERD__DISCORD_JOURNAL_HPP

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "helpers/log.h"

namespace tgloggerd {

/* A forwarding job as telegram_discord_queue holds it. */
struct DiscordJob {
	uint64_t	id = 0;          /* 0 = not stored */
	std::string	webhook_url;
	std::string	op;              /* text, media, edit or delete */
	int64_t		chat_id = 0;
	int64_t		message_id = 0;
	bool		preview_done = false;
	std::string	payload;         /* JSON */
};

/*
 * Keeps the Discord forwarder's unfinished jobs in the database, so the next
 * start can go on with them.
 *
 * One thread does every read and write, so the callers never wait for the
 * database and a job's row cannot be deleted before it is inserted. A job is
 * stored once it has waited for `delay`, which most never do; behind a stored
 * job of the same webhook it is stored at once, as it will wait too. Jobs of a
 * webhook are inserted in the order of add().
 *
 * The thread first loads what an earlier run left, as often as it takes, and
 * writes nothing before that.
 */
class DiscordJournal {
public:
	struct Store {
		std::function<std::vector<DiscordJob>(void)>	load;
		/* Inserts all or none, in order, and sets the ids. */
		std::function<void(std::vector<DiscordJob> &)>	insert;
		std::function<void(uint64_t)>			preview_done;
		std::function<void(uint64_t)>			remove;
	};

	struct Entry {
		DiscordJob			job;
		std::chrono::steady_clock::time_point due{};
		bool				ended = false;
		bool				preview_done = false;
	};
	using Ref = std::shared_ptr<Entry>;

	DiscordJournal(Store store, log_hd_t *l,
		       std::chrono::milliseconds delay);
	~DiscordJournal(void);

	DiscordJournal(const DiscordJournal &) = delete;
	DiscordJournal &operator=(const DiscordJournal &) = delete;

	/* @loaded gets the jobs of the earlier run, once, on the thread. */
	void start(std::function<void(std::vector<Ref>)> loaded);

	static Ref entry(DiscordJob job);
	/* The job was queued. It may have run already. */
	void add(const Ref &e);
	/* Its reply preview is sent; a resumed job must not repeat it. */
	void previewDone(const Ref &e);
	/* It is finished, one way or the other: forget it. */
	void ended(const Ref &e);

	/*
	 * Store every job that has not ended, forget those that have, and end
	 * the thread. Call it when no job can run any more. Returns how many
	 * jobs could not be stored.
	 */
	size_t stop(void);

private:
	using Clock = std::chrono::steady_clock;

	void run(void);
	void load(void);
	bool write(std::unique_lock<std::mutex> &lk, bool all);

	Store				store_;
	log_hd_t			*l_;
	std::chrono::milliseconds	delay_;
	std::function<void(std::vector<Ref>)> loaded_;

	std::mutex			mtx_;
	std::condition_variable		cv_;
	std::deque<Ref>			unstored_;
	/* Stored ones whose row no longer says what is true. */
	std::deque<Ref>			dirty_;
	/* Per webhook, how many jobs have a row. */
	std::map<std::string, size_t>	stored_;
	bool				stop_ = false;
	bool				failing_ = false;
	std::thread			thr_;
};

} /* namespace tgloggerd */

#endif /* #ifndef TGLOGGERD__DISCORD_JOURNAL_HPP */
