// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Copyright (C) 2026 Alviro Iskandar Setiawan <alviro.iskandar@gnuweeb.org>
 */
#include <tgloggerd/WebhookLanes.hpp>

#include <algorithm>
#include <exception>
#include <utility>

namespace tgloggerd {

namespace {

/* Added to every wait, so the retry lands after the limit's reset. */
constexpr std::chrono::milliseconds kMargin{ 50 };
/* Longest wait without a hint from the server; doubles from 1 s up to it. */
constexpr unsigned kMaxUnhintedSecs = 60;
/* Longest hint believed; also keeps the conversion below in range. */
constexpr double kMaxHintSecs = 86400.0;

} /* namespace */

WebhookLanes::WebhookLanes(size_t threads, size_t cap, log_hd_t *l)
	: cap_(cap)
	, l_(l)
{
	if (threads < 1)
		threads = 1;
	threads_.reserve(threads);
	for (size_t i = 0; i < threads; i++)
		threads_.emplace_back([this] { run(); });
}

WebhookLanes::~WebhookLanes(void)
{
	shutdown(std::chrono::milliseconds(0));
}

bool WebhookLanes::post(const std::string &key, std::string what, Job job,
			bool force)
{
	std::lock_guard<std::mutex> lk(mtx_);
	if (draining_)
		return false;
	auto it = lanes_.find(key);
	if (it == lanes_.end())
		it = lanes_.emplace(key, Lane{}).first;
	else if (cap_ && !force && it->second.q.size() >= cap_)
		return false;
	it->second.q.push_back({ std::move(what), std::move(job) });
	work_cv_.notify_one();
	return true;
}

void WebhookLanes::hold(void)
{
	std::lock_guard<std::mutex> lk(mtx_);
	held_ = true;
}

void WebhookLanes::resume(std::vector<Item> first)
{
	{
		std::lock_guard<std::mutex> lk(mtx_);
		for (auto it = first.rbegin(); it != first.rend(); ++it)
			lanes_[it->key].q.push_front({ std::move(it->what),
						       std::move(it->job) });
		held_ = false;
	}
	work_cv_.notify_all();
}

size_t WebhookLanes::size(void)
{
	std::lock_guard<std::mutex> lk(mtx_);
	size_t n = 0;
	for (const auto &l : lanes_)
		n += l.second.q.size();
	return n;
}

std::chrono::milliseconds WebhookLanes::wait_of(Lane &lane, const LaneResult &r)
{
	if (r.retry_after > 0.0) {
		lane.unhinted = 0;
		return std::chrono::milliseconds((int64_t)(
			std::min(r.retry_after, kMaxHintSecs) * 1000)) + kMargin;
	}
	const unsigned secs = std::min(1u << std::min(lane.unhinted, 6u),
				       kMaxUnhintedSecs);
	lane.unhinted++;
	return std::chrono::seconds(secs) + kMargin;
}

void WebhookLanes::run(void)
{
	std::unique_lock<std::mutex> lk(mtx_);
	while (!stop_) {
		if (held_) {
			work_cv_.wait(lk);
			continue;
		}
		/* Of the lanes ready to run, the one that waited longest. */
		const Clock::time_point now = Clock::now();
		Clock::time_point next = Clock::time_point::max();
		auto pick = lanes_.end();
		for (auto it = lanes_.begin(); it != lanes_.end(); ++it) {
			const Lane &c = it->second;
			if (c.busy)
				continue;
			const auto at = std::max(c.not_before, all_not_before_);
			if (at > now)
				next = std::min(next, at);
			else if (pick == lanes_.end() ||
				 c.served < pick->second.served)
				pick = it;
		}
		if (pick == lanes_.end()) {
			if (next == Clock::time_point::max())
				work_cv_.wait(lk);
			else
				work_cv_.wait_until(lk, next);
			continue;
		}

		/* While busy, the lane and its head stay where they are: only
		 * this thread pops from it. */
		Lane &lane = pick->second;
		Entry &head = lane.q.front();
		lane.busy = true;
		lane.served = ++turn_;
		lk.unlock();

		LaneResult r;
		try {
			r = head.job();
		} catch (const std::exception &e) {
			pr_error(l_, "discord: %s failed: %s",
				 head.what.c_str(), e.what());
		} catch (...) {
			pr_error(l_, "discord: %s failed", head.what.c_str());
		}

		lk.lock();
		lane.busy = false;
		if (r.limited) {
			const auto wait = wait_of(lane, r);
			const auto until = Clock::now() + wait;
			lane.not_before = until;
			if (r.global)
				all_not_before_ =
					std::max(all_not_before_, until);
			pr_debug(l_, "discord: %s is rate limited%s; again in"
				 " %lld ms (%zu queued)", head.what.c_str(),
				 r.global ? " (globally)" : "",
				 (long long)wait.count(), lane.q.size());
			if (stop_)
				drop_queued_locked();
		} else {
			lane.unhinted = 0;
			lane.q.pop_front();
			if (lane.q.empty())
				lanes_.erase(pick);
		}
		/* This lane may be ready again, or have a new time to wait
		 * for, and another thread may be the one to see to it. */
		work_cv_.notify_one();
		if (lanes_.empty())
			empty_cv_.notify_all();
	}
}

/* Drop the jobs of every lane that is not running one. */
size_t WebhookLanes::drop_queued_locked(void)
{
	size_t n = 0;
	for (auto it = lanes_.begin(); it != lanes_.end();) {
		std::deque<Entry> &q = it->second.q;
		/* The head of a busy lane is still running. */
		const size_t keep = it->second.busy ? 1 : 0;
		if (q.size() > keep) {
			pr_info(l_, "discord: stopping: %zu job(s) of a webhook"
				" not sent, from %s to %s",
				q.size() - keep, q[keep].what.c_str(),
				q.back().what.c_str());
			n += q.size() - keep;
			q.resize(keep);
		}
		it = q.empty() ? lanes_.erase(it) : std::next(it);
	}
	dropped_ += n;
	return n;
}

size_t WebhookLanes::shutdown(std::chrono::milliseconds grace)
{
	{
		std::unique_lock<std::mutex> lk(mtx_);
		draining_ = true;
		if (!held_)
			empty_cv_.wait_for(lk, grace,
					   [this] { return lanes_.empty(); });
		stop_ = true;
		drop_queued_locked();
	}
	work_cv_.notify_all();
	for (auto &t : threads_) {
		if (t.joinable())
			t.join();
	}
	return dropped_;
}

} /* namespace tgloggerd */
