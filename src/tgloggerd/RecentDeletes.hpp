// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Copyright (C) 2026 Alviro Iskandar Setiawan <alviro.iskandar@gnuweeb.org>
 */
#ifndef TGLOGGERD__RECENT_DELETES_HPP
#define TGLOGGERD__RECENT_DELETES_HPP

#include <cstdint>
#include <map>
#include <utility>

namespace tgloggerd {

/*
 * Telegram messages deleted in the last kTtl seconds, so the Discord
 * forwarder can tell that media it is about to queue, or a post it has just
 * made, belongs to a deleted message: media is queued when its file is
 * stored, which can be after the delete. A post queued before the delete
 * needs no entry however long it waits: the tombstone follows it in the
 * same webhook's queue.
 *
 * Not thread-safe: DiscordForwarder holds media_mtx_ around every call.
 */
class RecentDeletes {
public:
	/* Far longer than media of a live message is waited for. */
	static constexpr int64_t kTtl = 3600;

	void mark(int64_t chat_id, int64_t message_id, int64_t now)
	{
		sweep(now);
		until_[{ chat_id, message_id }] = now + kTtl;
	}

	bool contains(int64_t chat_id, int64_t message_id, int64_t now) const
	{
		auto it = until_.find({ chat_id, message_id });
		return it != until_.end() && it->second > now;
	}

	void sweep(int64_t now)
	{
		for (auto it = until_.begin(); it != until_.end();) {
			if (it->second <= now)
				it = until_.erase(it);
			else
				++it;
		}
	}

	size_t size(void) const { return until_.size(); }

private:
	std::map<std::pair<int64_t, int64_t>, int64_t> until_;
};

} /* namespace tgloggerd */

#endif /* #ifndef TGLOGGERD__RECENT_DELETES_HPP */
