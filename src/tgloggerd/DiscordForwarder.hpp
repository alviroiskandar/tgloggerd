// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Copyright (C) 2026 Alviro Iskandar Setiawan <alviro.iskandar@gnuweeb.org>
 */
#ifndef TGLOGGERD__DISCORD_FORWARDER_HPP
#define TGLOGGERD__DISCORD_FORWARDER_HPP

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "RecentDeletes.hpp"
#include "helpers/log.h"
#include "DB.hpp" /* DiscordWebhook */
#include "DiscordClient.hpp"
#include "DiscordJournal.hpp"
#include "FileToken.hpp"
#include "WebhookLanes.hpp"
#include "TDLib.hpp" /* ForwardMessage */

namespace tgloggerd {

struct DiscordOrigin;

/*
 * Mirrors live Telegram messages to Discord channels via incoming webhooks.
 *
 * forward() is called on the TDLib event thread and stays cheap: it looks the
 * chat up in an in-memory cache and queues the work, one job per webhook, in the
 * webhook's own FIFO lane (WebhookLanes). The jobs do the DB lookups (reply
 * quote, sender avatar) and the HTTP requests, so the event loop never blocks,
 * not even when a lane is full: a new post or an edit is then dropped.
 *
 * Posts, edits and tombstones of a webhook all go through its lane, so they
 * reach Discord in the order they happened on Telegram, and a rate limited one
 * is sent again after the wait Discord asks for, however often that takes. Jobs
 * that have to wait are kept in the database too (DiscordJournal), and the next
 * start goes on with them before anything new.
 *
 * Media is deferred: a live media message is recorded,
 * and forwarded (as a Discord embed/link) once its file finishes downloading
 * (on_media_stored, driven from the file pipeline) -- backfilled files, absent
 * from the pending set, are ignored. Avatar/media URLs are the web's public
 * /files/<token> links, minted with the shared WEB_APP_KEY.
 *
 * Each webhook forwards only the content types it has enabled (the FWD_* bits),
 * and a message is filtered part by part: the text or caption goes to the
 * webhooks that take text, the media to those that take its type. A webhook
 * that takes neither part gets nothing.
 */
class DiscordForwarder {
public:
	DiscordForwarder(DB *db, log_hd_t *l, size_t threads, size_t queue_cap,
			 int refresh_secs, std::string public_url,
			 const std::string &web_app_key);
	~DiscordForwarder(void);

	/* How long stop() goes on sending what is queued (default 3 s) before
	 * it stores the rest. */
	void setStopWait(std::chrono::milliseconds w) { stop_wait_ = w; }

	DiscordForwarder(const DiscordForwarder &) = delete;
	DiscordForwarder &operator=(const DiscordForwarder &) = delete;

	void start(void);
	void stop(void);

	/* Forward one live message. Called on the TDLib thread; returns fast. */
	void forward(const ForwardMessage &fm);

	/* A live message was edited: update its forwarded Discord message(s). */
	void forward_edit(const ForwardMessage &fm);

	/* A live message was deleted (for everyone): tombstone its forwarded
	 * Discord message(s) with a "(Deleted)" prefix instead of removing them. */
	void forward_delete(int64_t chat_id, int64_t message_id);

	/*
	 * A media file finished downloading/linking. If it belongs to a live
	 * message we recorded, forward it. Called from the file pipeline (files_
	 * worker), so it may run concurrently with forward().
	 */
	void on_media_stored(int64_t chat_id, int64_t message_id,
			     uint64_t files_id);

private:
	struct Sender {
		std::string name;
		std::string avatar_url;
	};
	struct PendingMedia {
		int64_t     deadline;
		int64_t     sender_id;
		int64_t     sender_chat_id;
		std::string sender_name;
		int64_t     reply_to_chat_id; /* the message this media replies to, */
		int64_t     reply_to_msg_id;  /* so its preview is posted with the media */
		bool        has_caption;      /* if so, build_text showed the preview */
		unsigned    type;             /* FWD_* bit of the media itself */
	};
	/* A webhook's guild/channel, to build a message jump link (from a
	 * one-time GET of the webhook, cached in webhook_info_). */
	struct WebhookInfo {
		std::string guild_id;
		std::string channel_id;
		bool ok(void) const {
			return !guild_id.empty() && !channel_id.empty();
		}
	};
	/* The replied-to message rendered as a reply embed (author + snippet). */
	struct ReplyInfo {
		Sender      sender;         /* replied message's author */
		std::string snippet;        /* replied text: <=5 lines, escaped */
		int64_t     chat_id = 0;    /* replied message (chat_id, message_id), */
		int64_t     message_id = 0; /* to resolve its Discord jump link */
		/*
		 * Set when the replied message did not originate on Telegram at
		 * all: it is a Discord message discordd bridged IN. Then the
		 * link is already known absolutely (the message lives in one
		 * Discord channel, not per-webhook) and `mention` addresses its
		 * real Discord author instead of the bridge bot.
		 */
		std::string jump_url;
		std::string mention;         /* "<@id>", rendered in content */
		std::string mention_user_id; /* that id alone, to allow the ping */
		/*
		 * The channel the origin message lives in. A chat can mirror
		 * to several webhooks, and the author should be NOTIFIED once,
		 * where their conversation is -- not once per mirror. Only the
		 * webhook posting into this channel allows the ping; the rest
		 * render the same mention as plain, silent text.
		 */
		std::string origin_channel_id;
		bool        ok = false;
	};

	/* One HTTP request of a job, and what to do once it is through. */
	struct Request {
		enum class Op { Preview, Post, Edit, Tombstone };
		Op		op;
		std::string	url;
		std::string	payload;
		std::string	discord_id;     /* Edit, Tombstone: its target */
		const char	*kind = nullptr; /* Post: "text" or "media" */
	};
	/*
	 * Makes a job's requests, once, when the job first runs: by then
	 * everything queued before it has been sent, and recorded. The
	 * webhook info GET may be rate limited too; the result says so and
	 * the builder runs again.
	 */
	using Builder = std::function<LaneResult(std::vector<Request> &)>;

	/* Queue the job @j, whose requests @build makes. */
	void enqueue(DiscordJob j, Builder build, bool force = false);
	/* The lane's job for @e; ends it in the journal when it is done. */
	WebhookLanes::Item lane_job(DiscordJournal::Ref e, Builder build);
	LaneResult send(const DiscordJournal::Ref &e,
			std::vector<Request> &reqs, size_t &next);
	/* Queue the jobs an earlier run left, ahead of all others. */
	void resume(std::vector<DiscordJournal::Ref> stored);
	/* The builder of a stored job; throws when it cannot be read. */
	Builder builder_of(const DiscordJob &j);
	void posted(int64_t chat_id, int64_t message_id, const Request &rq,
		    const std::string &discord_id, std::vector<Request> &reqs);

	std::vector<DiscordWebhook> webhooks_for(int64_t chat_id);
	/* Whether the webhook is still enabled for the chat. */
	bool still_enabled(int64_t chat_id, const std::string &url);
	/*
	 * True when `sender_id` is one of the bots discordd forwards Discord
	 * messages into Telegram with. Such a message originated on Discord,
	 * so mirroring it back would show the sender their own message twice.
	 */
	bool is_bridge_bot(int64_t sender_id);
	/* False when the webhooks could not be read. */
	bool reload(void);
	void refresh_loop(void);

	/* The replied message's author when it came from Discord: their real
	 * Discord identity and avatar, not the bridge bot's. */
	Sender discord_origin_sender(const DiscordOrigin &o) const;
	Sender resolve_sender(int64_t chat_id, int64_t sender_id,
			      int64_t sender_chat_id,
			      const std::string &known_name);
	std::string media_url(uint64_t files_id) const;
	/* Resolve the reply (if any) into an embed's author + snippet. */
	ReplyInfo resolve_reply(const ForwardMessage &fm);
	/* Build the reply embed JSON fragment; jump_url makes the author clickable. */
	std::string reply_embed(const ReplyInfo &ri,
				const std::string &jump_url) const;
	/* Discord jump link to the replied message in `webhook_url`'s channel, or
	 * "" if it wasn't forwarded there / the webhook's guild is unknown.
	 * @lr as webhook_info(). */
	std::string reply_jump_url(const std::string &webhook_url,
				   int64_t reply_chat_id, int64_t reply_msg_id,
				   LaneResult &lr);
	/* Guild/channel of a webhook (cached; one GET per webhook). Sets @lr
	 * when the GET was rate limited. */
	WebhookInfo webhook_info(const std::string &webhook_url,
				 LaneResult &lr);
	/* Add the replied-message preview as its own (untracked) message to one
	 * webhook, so a following post renders below it. */
	LaneResult add_reply_preview(const std::string &webhook_url,
				     const Sender &s, const ReplyInfo &ri,
				     std::vector<Request> &reqs);
	/*
	 * `ping_user_id`, when set, is the ONE user a mention in `content` is
	 * permitted to notify. Everything else stays unpingable.
	 */
	std::string build_payload(const Sender &s, const std::string &content,
				  const std::string &embed,
				  const std::string &ping_user_id = std::string()) const;

	/* The builders of the jobs for one webhook. An edit or a delete also
	 * covers, when @strays is set, the messages on webhooks that are not
	 * among @hooks (any more). */
	LaneResult build_text(const ForwardMessage &fm, const DiscordWebhook &hook,
			      std::vector<Request> &reqs);
	LaneResult build_media(int64_t chat_id, int64_t message_id,
			       const PendingMedia &pm, uint64_t files_id,
			       const DiscordWebhook &hook,
			       std::vector<Request> &reqs);
	void build_edit(const ForwardMessage &fm, const std::string &url,
			const std::vector<DiscordWebhook> &hooks, bool strays,
			std::vector<Request> &reqs);
	void build_tombstones(int64_t chat_id, int64_t message_id,
			      const std::string &url,
			      const std::vector<DiscordWebhook> &hooks,
			      bool strays, std::vector<Request> &reqs);
	void sweep_pending_locked(int64_t now);

	DB		*db_;
	log_hd_t	*l_;
	int		refresh_secs_;
	std::string	public_url_;   /* e.g. https://tgd.gnuweeb.org (no slash) */
	int64_t		media_ttl_ = 120; /* seconds to wait for a media file */

	DiscordClient	client_;
	FileToken	token_;
	WebhookLanes	lanes_;
	DiscordJournal	journal_;
	std::chrono::milliseconds stop_wait_{ 3000 };
	/* The webhooks were read at least once. */
	std::atomic<bool> hooks_known_{ false };

	std::mutex	cache_mtx_;
	std::unordered_map<int64_t, std::vector<DiscordWebhook>> cache_;
	/* Telegram user ids of discordd's forwarding bots; see is_bridge_bot.
	 * Reloaded with the webhook cache, under cache_mtx_. */
	std::vector<int64_t> bridge_bots_;

	std::mutex	webhook_info_mtx_;
	std::unordered_map<std::string, WebhookInfo> webhook_info_;

	std::mutex	media_mtx_;
	std::map<std::pair<int64_t, int64_t>, PendingMedia> pending_media_;
	/* Deleted while a post or its media could still be on the way;
	 * under media_mtx_ too (forward_delete, on_media_stored, posted).
	 * media_mtx_ is also held while a message's jobs are queued, so its
	 * media lands behind its text and nothing of it behind its delete. */
	RecentDeletes	recent_deletes_;

	std::thread			refresh_thr_;
	std::mutex			wake_mtx_;
	std::condition_variable		wake_cv_;
	std::atomic<bool>		stop_{false};
	bool				started_ = false;
};

} /* namespace tgloggerd */

#endif /* #ifndef TGLOGGERD__DISCORD_FORWARDER_HPP */
