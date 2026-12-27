// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Copyright (C) 2026 Alviro Iskandar Setiawan <alviro.iskandar@gnuweeb.org>
 */
#include <tgloggerd/DiscordJournal.hpp>

#include <algorithm>
#include <exception>
#include <utility>

namespace tgloggerd {

namespace {

/* Between tries while the database refuses. */
constexpr std::chrono::milliseconds kRetry{ 1000 };

} /* namespace */

DiscordJournal::DiscordJournal(Store store, log_hd_t *l,
			       std::chrono::milliseconds delay)
	: store_(std::move(store))
	, l_(l)
	, delay_(delay)
{
}

DiscordJournal::~DiscordJournal(void)
{
	stop();
}

void DiscordJournal::start(std::function<void(std::vector<Ref>)> loaded)
{
	loaded_ = std::move(loaded);
	thr_ = std::thread([this] { run(); });
}

DiscordJournal::Ref DiscordJournal::entry(DiscordJob job)
{
	auto e = std::make_shared<Entry>();
	e->preview_done = job.preview_done;
	e->job = std::move(job);
	return e;
}

void DiscordJournal::add(const Ref &e)
{
	std::lock_guard<std::mutex> lk(mtx_);
	if (e->ended)
		return;
	e->due = Clock::now() + delay_;
	unstored_.push_back(e);
	cv_.notify_one();
}

void DiscordJournal::previewDone(const Ref &e)
{
	std::lock_guard<std::mutex> lk(mtx_);
	e->preview_done = true;
	dirty_.push_back(e);
	cv_.notify_one();
}

void DiscordJournal::ended(const Ref &e)
{
	std::lock_guard<std::mutex> lk(mtx_);
	e->ended = true;
	dirty_.push_back(e);
	cv_.notify_one();
}

/*
 * One round of writes: inserts, then what changed on stored jobs, both as
 * they stand now. A job that ends while its insert is under way is in dirty_
 * by the next round, with its id set. @all stores every job, due or not.
 * False when the database refused something; it is still queued then.
 */
bool DiscordJournal::write(std::unique_lock<std::mutex> &lk, bool all)
{
	const Clock::time_point now = Clock::now();
	std::vector<Ref> batch;
	std::vector<DiscordJob> rows;
	for (auto it = unstored_.begin(); it != unstored_.end();) {
		Entry &e = **it;
		if (e.ended) {
			it = unstored_.erase(it);
			continue;
		}
		/* A webhook's jobs come due in order: one behind a job that
		 * is not due is not due either. */
		if (all || e.due <= now || stored_.count(e.job.webhook_url)) {
			e.job.preview_done = e.preview_done;
			batch.push_back(*it);
			rows.push_back(e.job);
		}
		++it;
	}

	try {
		if (!rows.empty()) {
			lk.unlock();
			store_.insert(rows);
			lk.lock();
			for (size_t i = 0; i < batch.size(); i++) {
				batch[i]->job.id = rows[i].id;
				stored_[rows[i].webhook_url]++;
			}
			unstored_.erase(
				std::remove_if(unstored_.begin(),
					       unstored_.end(),
					       [](const Ref &e) {
						       return e->job.id != 0;
					       }),
				unstored_.end());
		}
		while (!dirty_.empty()) {
			const Ref e = dirty_.front();
			const uint64_t id = e->job.id;
			const bool ended = e->ended;
			const bool preview = e->preview_done &&
					     !e->job.preview_done;
			if (id && (ended || preview)) {
				lk.unlock();
				if (ended)
					store_.remove(id);
				else
					store_.preview_done(id);
				lk.lock();
				e->job.preview_done = e->job.preview_done ||
						      preview;
			}
			/* Without a row, an ended job is dropped above, and
			 * the insert covers a preview. */
			dirty_.pop_front();
			if (id && ended) {
				e->job.id = 0;
				auto s = stored_.find(e->job.webhook_url);
				if (s != stored_.end() && --s->second == 0)
					stored_.erase(s);
			}
		}
	} catch (const std::exception &ex) {
		if (!lk.owns_lock())
			lk.lock();
		if (!failing_)
			pr_error(l_, "discord: cannot store the queue: %s",
				 ex.what());
		failing_ = true;
		return false;
	}
	if (failing_)
		pr_info(l_, "discord: the queue is stored again");
	failing_ = false;
	return true;
}

void DiscordJournal::load(void)
{
	for (bool logged = false;;) {
		std::vector<DiscordJob> jobs;
		try {
			jobs = store_.load();
		} catch (const std::exception &e) {
			if (!logged)
				pr_error(l_, "discord: cannot load the stored"
					 " queue, nothing is sent until it is:"
					 " %s", e.what());
			logged = true;
			std::unique_lock<std::mutex> lk(mtx_);
			if (cv_.wait_for(lk, kRetry, [this] { return stop_; }))
				return;
			continue;
		}
		std::vector<Ref> refs;
		refs.reserve(jobs.size());
		for (auto &j : jobs)
			refs.push_back(entry(std::move(j)));
		{
			std::lock_guard<std::mutex> lk(mtx_);
			for (const auto &e : refs)
				stored_[e->job.webhook_url]++;
		}
		if (!refs.empty())
			pr_info(l_, "discord: resuming %zu stored job(s)",
				refs.size());
		loaded_(std::move(refs));
		return;
	}
}

void DiscordJournal::run(void)
{
	load();

	std::unique_lock<std::mutex> lk(mtx_);
	while (!stop_) {
		if (!write(lk, false)) {
			cv_.wait_for(lk, kRetry, [this] { return stop_; });
			continue;
		}
		if (stop_ || !dirty_.empty())
			continue;
		/*
		 * Until the first job comes due. One that was added while
		 * write() had the lock released may belong behind a stored
		 * one: look at them all.
		 */
		Clock::time_point next = Clock::time_point::max();
		for (const auto &e : unstored_) {
			if (e->ended)
				continue;
			next = stored_.count(e->job.webhook_url)
					? Clock::time_point::min()
					: std::min(next, e->due);
			if (next == Clock::time_point::min())
				break;
		}
		if (next == Clock::time_point::max())
			cv_.wait(lk);
		else if (next > Clock::now())
			cv_.wait_until(lk, next);
	}
	/* Nothing changes any more. Twice, for a lost connection. */
	if (!write(lk, true))
		write(lk, true);
}

size_t DiscordJournal::stop(void)
{
	{
		std::lock_guard<std::mutex> lk(mtx_);
		stop_ = true;
	}
	cv_.notify_all();
	if (thr_.joinable())
		thr_.join();
	return (size_t)std::count_if(unstored_.begin(), unstored_.end(),
				     [](const Ref &e) { return !e->ended; });
}

} /* namespace tgloggerd */
