// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Copyright (C) 2026 Alviro Iskandar Setiawan <alviro.iskandar@gnuweeb.org>
 */
#include "DiscordForwarder.hpp"

#include "DB.hpp"
#include "CompactId.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <ctime>
#include <exception>
#include <memory>
#include <optional>
#include <stdexcept>
#include <utility>

namespace tgloggerd {

namespace {

/* Left-bar accent of the reply embed (a muted green, matching the reference). */
constexpr int kReplyColor = 0x2ecc71;

/* Value of a top-level string field in a small JSON body: "field":"<value>".
 * Returns "" if the field is absent or not a string (e.g. "field":null). */
std::string json_str_field(const std::string &body, const char *field)
{
	std::string key = std::string("\"") + field + "\":\"";
	size_t p = body.find(key);
	if (p == std::string::npos)
		return std::string();
	p += key.size();
	size_t e = body.find('"', p);
	if (e == std::string::npos)
		return std::string();
	return body.substr(p, e - p);
}

/* Truncate `s` to at most max_bytes without splitting a UTF-8 sequence. */
std::string utf8_truncate(const std::string &s, size_t max_bytes)
{
	if (s.size() <= max_bytes)
		return s;
	size_t cut = max_bytes;
	while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80)
		cut--;
	return s.substr(0, cut);
}

/* Discord caps a webhook username at 80 characters. */
constexpr size_t kMaxUsername = 80;

/*
 * The display name for a forwarded message's author:
 *
 *     First Last (cx:<b64 user id>:<b64 message id>)
 *
 * The suffix stamps the sender's user id and the message's id in reversible
 * base64 (see CompactId.hpp) so a reader -- or a tool -- can recover exactly
 * which Telegram user and message a forward came from. The ids are never
 * shortened; if the whole label would exceed Discord's 80-character cap, the
 * name is truncated instead (last name first, since it trims from the end),
 * leaving the identifier intact. `name` is the already-joined "First Last".
 */
std::string forwarded_author_name(const std::string &name, int64_t user_id,
				  int64_t message_id)
{
	std::string suffix = " (cx:" +
			     compactid::encode((uint64_t)user_id) + ":" +
			     compactid::encode((uint64_t)message_id) + ")";

	/*
	 * utf8_truncate counts bytes; Discord counts code points, and every code
	 * point is at least one byte, so an 80-byte budget never exceeds 80 code
	 * points -- a safe under-approximation, matching the rest of this file.
	 */
	if (name.size() + suffix.size() <= kMaxUsername)
		return name + suffix;
	size_t budget = suffix.size() >= kMaxUsername
				? 0
				: kMaxUsername - suffix.size();
	return utf8_truncate(name, budget) + suffix;
}

/*
 * Backslash-escape Discord markdown metacharacters so forwarded Telegram text
 * renders verbatim. Notably `<...>` is otherwise consumed as an autolink
 * (`<a@b.com>`, `<http://x>`) or a mention/emoji/timestamp token (`<@123>`),
 * which silently drops the angle brackets. Backticks/asterisks/underscores/
 * tildes/pipes are the inline-formatting markers.
 */
bool is_md_special(char c)
{
	switch (c) {
	case '\\': case '`': case '*': case '_':
	case '~': case '|': case '<': case '>':
		return true;
	default:
		return false;
	}
}

std::string discord_escape(const std::string &s)
{
	std::string o;
	o.reserve(s.size() + s.size() / 8 + 4);
	for (char c : s) {
		if (is_md_special(c))
			o += '\\';
		o += c;
	}
	return o;
}

/*
 * Render Telegram text + formatting entities as escaped Discord markdown.
 *
 * Entity offsets/lengths are UTF-16 code units, so we walk the UTF-8 text code
 * point by code point tracking the UTF-16 offset. At each offset we emit the
 * markers for entities closing/opening there; between them, ordinary text is
 * escaped, but the inside of a code/inline-code span is emitted verbatim (and
 * other entities nested in it are dropped, since Discord code is literal).
 * Blockquotes are rendered as a "> " prefix on each of their lines.
 */
std::string render_markdown(const std::string &text,
			    const std::vector<FmtEntity> &ents)
{
	if (ents.empty())
		return discord_escape(text);

	auto in_range = [](const std::vector<std::pair<int32_t, int32_t>> &rs,
			   int32_t u) {
		for (const auto &r : rs)
			if (u >= r.first && u < r.second)
				return true;
		return false;
	};

	std::vector<std::pair<int32_t, int32_t>> raw_ranges; /* code/pre */
	std::vector<std::pair<int32_t, int32_t>> bq_ranges;  /* block quote */
	for (const auto &e : ents) {
		if (e.type == FmtEntity::Type::Code ||
		    e.type == FmtEntity::Type::Pre)
			raw_ranges.push_back({ e.offset, e.offset + e.length });
		else if (e.type == FmtEntity::Type::BlockQuote)
			bq_ranges.push_back({ e.offset, e.offset + e.length });
	}

	/* Marker insertions. kind 0 = close, 1 = open; key orders same-position
	 * markers so spans nest (outer opens first / closes last). */
	struct Ev { int32_t at; int kind; int32_t key; std::string mark; };
	std::vector<Ev> evs;
	for (const auto &e : ents) {
		int32_t s = e.offset, en = e.offset + e.length;
		std::string open, close;
		switch (e.type) {
		case FmtEntity::Type::Bold:          open = close = "**"; break;
		case FmtEntity::Type::Italic:        open = close = "*";  break;
		case FmtEntity::Type::Underline:     open = close = "__"; break;
		case FmtEntity::Type::Strikethrough: open = close = "~~"; break;
		case FmtEntity::Type::Spoiler:       open = close = "||"; break;
		case FmtEntity::Type::Code:          open = close = "`";  break;
		case FmtEntity::Type::Pre:
			open = "```" + e.language + "\n";
			close = "\n```";
			break;
		default:
			continue; /* BlockQuote via bq_ranges; Other = plain */
		}
		/* A non-code span inside a code/pre range would print literally; drop it. */
		if (e.type != FmtEntity::Type::Code && e.type != FmtEntity::Type::Pre &&
		    (in_range(raw_ranges, s) || in_range(raw_ranges, en - 1)))
			continue;
		evs.push_back({ s,  1, -en, open });
		evs.push_back({ en, 0, -s,  close });
	}
	std::sort(evs.begin(), evs.end(), [](const Ev &a, const Ev &b) {
		if (a.at != b.at)     return a.at < b.at;
		if (a.kind != b.kind) return a.kind < b.kind; /* close before open */
		return a.key < b.key;
	});

	std::string out;
	out.reserve(text.size() + text.size() / 4 + 16);
	size_t ei = 0;
	int32_t u = 0;            /* current UTF-16 offset */
	bool line_start = true;
	for (size_t i = 0; i < text.size();) {
		if (line_start && in_range(bq_ranges, u))
			out += "> ";
		while (ei < evs.size() && evs[ei].at == u)
			out += evs[ei++].mark;

		unsigned char c0 = static_cast<unsigned char>(text[i]);
		int len = 1;
		uint32_t cp = c0;
		if (c0 >= 0xF0)      { len = 4; cp = c0 & 0x07; }
		else if (c0 >= 0xE0) { len = 3; cp = c0 & 0x0F; }
		else if (c0 >= 0xC0) { len = 2; cp = c0 & 0x1F; }
		if (i + (size_t)len > text.size())
			len = 1;
		for (int k = 1; k < len; k++)
			cp = (cp << 6) | (static_cast<unsigned char>(text[i + k]) & 0x3F);

		if (len == 1 && !in_range(raw_ranges, u) && is_md_special((char)c0))
			out += '\\';
		out.append(text, i, len);

		line_start = (len == 1 && c0 == '\n');
		u += (cp > 0xFFFF) ? 2 : 1;
		i += (size_t)len;
	}
	/* Emit any remaining markers (closes at end; also any past-end from
	 * malformed offsets, so nothing is left unbalanced). */
	while (ei < evs.size())
		out += evs[ei++].mark;
	return out;
}

/* utf8_truncate that also never ends on a dangling escape backslash (which the
 * cut could leave behind after discord_escape). */
std::string truncate_escaped(const std::string &s, size_t max_bytes)
{
	std::string t = utf8_truncate(s, max_bytes);
	size_t bs = 0;
	while (bs < t.size() &&
	       static_cast<unsigned char>(t[t.size() - 1 - bs]) == '\\')
		bs++;
	if (bs & 1)
		t.pop_back();
	return t;
}

/*
 * A reply embed's description is capped by Discord at 4096 characters; stay
 * comfortably under that, and show at most this many lines of the replied
 * message.
 */
constexpr size_t kReplyMaxChars = 4000;
constexpr size_t kReplyMaxLines = 5;

/*
 * The replied message rendered for a reply embed: at most kReplyMaxLines lines,
 * discord-escaped, and no longer than kReplyMaxChars, with a literal "[...]"
 * appended whenever anything was dropped -- lines beyond the fifth, or text
 * beyond the character budget. The budget always reserves room for the "[...]",
 * so the marker itself is never cut. Returns the finished (escaped) description;
 * the caller only JSON-encodes it.
 */
std::string reply_preview(const std::string &text)
{
	static constexpr char kEllipsis[] = "[...]";
	constexpr size_t kEllipsisLen = sizeof(kEllipsis) - 1;

	/* Keep the first kReplyMaxLines lines; remember whether more follow. */
	size_t end = text.size();
	bool more_lines = false;
	size_t nl = 0;
	for (size_t i = 0; i < text.size(); i++) {
		if (text[i] != '\n')
			continue;
		if (++nl == kReplyMaxLines) {
			end = i; /* cut just before the kReplyMaxLines-th '\n' */
			more_lines = i + 1 < text.size();
			break;
		}
	}

	std::string esc = discord_escape(text.substr(0, end));

	bool len_cut = false;
	if (esc.size() > kReplyMaxChars - kEllipsisLen) {
		esc = truncate_escaped(esc, kReplyMaxChars - kEllipsisLen);
		len_cut = true;
	}
	if (more_lines || len_cut)
		esc += kEllipsis;
	return esc;
}

/* Whether a stored file should render as an inline Discord image embed. */
bool is_image(const std::string &file_type, const std::string &ext)
{
	if (file_type == "photo")
		return true;
	return ext == "jpg" || ext == "jpeg" || ext == "png" ||
	       ext == "gif" || ext == "webp";
}

int64_t now_epoch(void)
{
	return (int64_t)std::time(nullptr);
}

/*
 * What a webhook taking @types gets of @fm's text and summary line
 * (ForwardFilter.hpp), rendered for Discord and fitted into its 2000-char
 * limit; empty when it gets neither. The summary is plain text after the
 * text, so the entities, which index into the text, stay valid.
 */
std::string render_text_parts(const ForwardMessage &fm, unsigned types)
{
	const ForwardParts p = forward_parts(fm.kind, fm.has_file, types);
	std::string out;
	if (p.text && !fm.text.empty())
		out = render_markdown(fm.text, fm.entities);
	if (p.summary && !fm.summary.empty()) {
		if (!out.empty())
			out += "\n";
		out += discord_escape(fm.summary);
	}
	return truncate_escaped(out, 2000);
}

/* The FWD_* bits of the webhook posting to @url, or every bit when the
 * webhook is gone (it then gets what it was sent before). */
unsigned types_of(const std::vector<DiscordWebhook> &hooks,
		  const std::string &url)
{
	for (const auto &w : hooks)
		if (w.webhook_url == url)
			return w.types;
	return ~0u;
}

/* What a webhook edit sets: only the content, leaving the reply embed (and
 * username/avatar) intact. */
std::string edit_payload(const std::string &content)
{
	return "{\"content\":\"" + json_escape(content) +
	       "\",\"allowed_mentions\":{\"parse\":[]}}";
}

LaneResult limit_of(const DiscordResponse &r)
{
	return { true, r.global, r.retry_after };
}

/* Whether a message on @url is the business of the job for @own: its own
 * webhook, or with @strays any that is not among @hooks. */
bool covers(const std::string &own, const std::vector<DiscordWebhook> &hooks,
	    bool strays, const std::string &url)
{
	if (url == own)
		return true;
	return strays && std::none_of(hooks.begin(), hooks.end(),
				      [&url](const DiscordWebhook &w) {
					      return w.webhook_url == url;
				      });
}

/* A job that waits this long is stored in the database. */
constexpr std::chrono::milliseconds kStoreDelay{ 1000 };

/* A job's payload in telegram_discord_queue. ASCII, whatever the text. */
std::string dump(const nlohmann::json &j)
{
	return j.dump(-1, ' ', true, nlohmann::json::error_handler_t::replace);
}

nlohmann::json to_json(const ForwardMessage &fm)
{
	nlohmann::json ents = nlohmann::json::array();
	for (const auto &e : fm.entities)
		ents.push_back({ e.offset, e.length, (int)e.type, e.language });
	return { { "sender_id", fm.sender_id },
		 { "sender_chat_id", fm.sender_chat_id },
		 { "sender_name", fm.sender_name },
		 { "text", fm.text },
		 { "entities", std::move(ents) },
		 { "summary", fm.summary },
		 { "kind", fm.kind },
		 { "reply_to_chat_id", fm.reply_to_chat_id },
		 { "reply_to_msg_id", fm.reply_to_msg_id },
		 { "has_file", fm.has_file } };
}

ForwardMessage message_of(const DiscordJob &job, const nlohmann::json &j)
{
	ForwardMessage fm;
	fm.chat_id = job.chat_id;
	fm.message_id = job.message_id;
	fm.sender_id = j.at("sender_id");
	fm.sender_chat_id = j.at("sender_chat_id");
	fm.sender_name = j.at("sender_name");
	fm.text = j.at("text");
	for (const auto &e : j.at("entities")) {
		const int type = e.at(2);
		if (type < 0 || type > (int)FmtEntity::Type::Other)
			continue;
		fm.entities.push_back({ e.at(0), e.at(1),
					(FmtEntity::Type)type, e.at(3) });
	}
	fm.summary = j.at("summary");
	fm.kind = j.at("kind");
	fm.reply_to_chat_id = j.at("reply_to_chat_id");
	fm.reply_to_msg_id = j.at("reply_to_msg_id");
	fm.has_file = j.at("has_file");
	return fm;
}

/* How the log names a job. */
std::string label_of(const DiscordJob &j)
{
	const char *what = j.op == "text"   ? "the text"
			   : j.op == "media" ? "the media"
			   : j.op == "edit"  ? "an edit"
					     : "a delete";
	return std::string(what) + " of chat_id=" + std::to_string(j.chat_id) +
	       " msg_id=" + std::to_string(j.message_id);
}

/* Keep the webhooks that forward content of `type`. */
std::vector<DiscordWebhook> hooks_taking(std::vector<DiscordWebhook> hooks,
					 unsigned type)
{
	hooks.erase(std::remove_if(hooks.begin(), hooks.end(),
				   [type](const DiscordWebhook &w) {
					   return !(w.types & type);
				   }),
		    hooks.end());
	return hooks;
}

} /* namespace */

DiscordForwarder::DiscordForwarder(DB *db, log_hd_t *l, size_t threads,
				   size_t queue_cap, int refresh_secs,
				   std::string public_url,
				   const std::string &web_app_key)
	: db_(db), l_(l), refresh_secs_(refresh_secs < 1 ? 1 : refresh_secs),
	  public_url_(std::move(public_url)), lanes_(threads, queue_cap, l),
	  journal_({ [this] {
			     /* Without the webhooks, every stored post would
			      * look like one for a webhook switched off. */
			     if (!hooks_known_ && !reload())
				     throw std::runtime_error(
					     "the webhooks are not loaded");
			     return db_->loadDiscordJobs();
		     },
		     [db](std::vector<DiscordJob> &j) {
			     db->insertDiscordJobs(j);
		     },
		     [db](uint64_t id) { db->setDiscordJobPreviewDone(id); },
		     [db](uint64_t id) { db->deleteDiscordJob(id); } },
		   l, kStoreDelay)
{
	DiscordClient::global_init();
	if (!public_url_.empty() && public_url_.back() == '/')
		public_url_.pop_back();
	if (public_url_.empty()) {
		pr_warn(l_, "discord: TG_DISCORD_PUBLIC_URL unset; avatars and "
			    "media links are disabled");
	} else if (!token_.init(web_app_key)) {
		pr_warn(l_, "discord: WEB_APP_KEY unusable; avatars and media "
			    "links are disabled");
	}
}

DiscordForwarder::~DiscordForwarder(void)
{
	stop();
}

void DiscordForwarder::start(void)
{
	if (started_)
		return;
	started_ = true;
	/* Behind what an earlier run left: hold until that is loaded. */
	lanes_.hold();
	reload();
	journal_.start([this](std::vector<DiscordJournal::Ref> stored) {
		resume(std::move(stored));
	});
	refresh_thr_ = std::thread([this] { refresh_loop(); });
}

void DiscordForwarder::stop(void)
{
	if (!started_)
		return;
	{
		std::lock_guard<std::mutex> lk(wake_mtx_);
		stop_ = true;
	}
	wake_cv_.notify_all();
	if (refresh_thr_.joinable())
		refresh_thr_.join();
	const size_t queued = lanes_.size();
	if (queued)
		pr_info(l_, "discord: stopping; sending %zu queued job(s) for up"
			" to %lld ms", queued, (long long)stop_wait_.count());
	/* No job runs after this, so what the journal stores is final. */
	const size_t unsent = lanes_.shutdown(stop_wait_);
	const size_t lost = journal_.stop();
	if (lost)
		pr_warn(l_, "discord: %zu unsent job(s) could not be stored and"
			" are lost", lost);
	else if (unsent)
		pr_info(l_, "discord: %zu unsent job(s) stored for the next"
			" start", unsent);
	started_ = false;
}

std::vector<DiscordWebhook> DiscordForwarder::webhooks_for(int64_t chat_id)
{
	std::lock_guard<std::mutex> lk(cache_mtx_);
	auto it = cache_.find(chat_id);
	if (it == cache_.end())
		return {};
	return it->second;
}

bool DiscordForwarder::still_enabled(int64_t chat_id, const std::string &url)
{
	for (const auto &w : webhooks_for(chat_id))
		if (w.webhook_url == url)
			return true;
	return false;
}

bool DiscordForwarder::reload(void)
{
	std::vector<DiscordWebhook> rows;
	try {
		rows = db_->loadDiscordWebhooks();
	} catch (const std::exception &e) {
		pr_error(l_, "discord: failed to load webhooks: %s", e.what());
		return false;
	}

	std::unordered_map<int64_t, std::vector<DiscordWebhook>> next;
	for (const auto &w : rows)
		next[w.chat_id].push_back(w);

	/*
	 * Loaded on the same cycle as the webhooks so a newly configured
	 * discordd route stops echoing within one refresh interval rather
	 * than needing a restart. A failure here is not fatal: keep the
	 * previous list rather than dropping the loop guard entirely.
	 */
	std::vector<int64_t> bots;
	bool bots_ok = true;
	try {
		bots = db_->loadForwardingBotUserIds();
	} catch (const std::exception &e) {
		bots_ok = false;
		pr_error(l_, "discord: failed to load bridge bot ids: %s",
			 e.what());
	}

	size_t n_hooks = rows.size();
	size_t n_chats = next.size();
	size_t n_bots;
	{
		std::lock_guard<std::mutex> lk(cache_mtx_);
		cache_.swap(next);
		if (bots_ok)
			bridge_bots_.swap(bots);
		n_bots = bridge_bots_.size();
	}
	pr_info(l_,
		"discord: loaded %zu webhook(s) across %zu chat(s), %zu bridge bot(s)",
		n_hooks, n_chats, n_bots);
	hooks_known_ = true;
	return true;
}

bool DiscordForwarder::is_bridge_bot(int64_t sender_id)
{
	if (!sender_id)
		return false;
	std::lock_guard<std::mutex> lk(cache_mtx_);
	for (int64_t id : bridge_bots_) {
		if (id == sender_id)
			return true;
	}
	return false;
}

void DiscordForwarder::refresh_loop(void)
{
	std::unique_lock<std::mutex> lk(wake_mtx_);
	while (!stop_) {
		wake_cv_.wait_for(lk, std::chrono::seconds(refresh_secs_),
				  [this] { return stop_.load(); });
		if (stop_)
			break;
		lk.unlock();
		reload();
		const size_t queued = lanes_.size();
		if (queued)
			pr_info(l_, "discord: %zu job(s) queued", queued);
		lk.lock();
	}
}

std::string DiscordForwarder::media_url(uint64_t files_id) const
{
	if (public_url_.empty() || !token_.ready())
		return std::string();
	std::string tok = token_.encrypt(files_id);
	if (tok.empty())
		return std::string();
	return public_url_ + "/files/" + tok;
}

DiscordForwarder::Sender
DiscordForwarder::resolve_sender(int64_t chat_id, int64_t sender_id,
				 int64_t sender_chat_id,
				 const std::string &known_name)
{
	Sender s;
	try {
		if (sender_id != 0) {
			/*
			 * TDLib names a contact as the account saved them;
			 * show the own name the logger keeps instead, when
			 * one is known.
			 */
			auto u = db_->getSenderUser(sender_id);
			s.name = models::mirroredSenderName(u ? &u->name
							      : nullptr,
							    known_name);
			if (u && u->photo_file_id)
				s.avatar_url = media_url(*u->photo_file_id);
		} else {
			int64_t cid = sender_chat_id != 0 ? sender_chat_id : chat_id;
			ChatPhoto cp = db_->getGroupPhoto(cid);
			s.name = known_name.empty() ? cp.title : known_name;
			if (cp.photo_file_id)
				s.avatar_url = media_url(*cp.photo_file_id);
		}
	} catch (const std::exception &e) {
		pr_warn(l_, "discord: sender lookup failed: %s", e.what());
		s.name = known_name;
	}
	if (s.name.empty())
		s.name = "Telegram";
	s.name = utf8_truncate(s.name, 80);
	return s;
}

/*
 * A Discord user, rendered the way discordd renders them going the other way:
 * username#discriminator. The global name is deliberately not used -- it is not
 * unique and is often long, whereas username#discriminator identifies the
 * account. Discord moved most accounts to a "0" discriminator, which is kept
 * rather than special-cased so every author renders the same shape.
 */
DiscordForwarder::Sender
DiscordForwarder::discord_origin_sender(const DiscordOrigin &o) const
{
	Sender s;
	s.name = o.username;
	if (!o.discriminator.empty())
		s.name += "#" + o.discriminator;
	if (s.name.empty())
		s.name = "Discord";
	s.name = utf8_truncate(s.name, kMaxUsername);

	/*
	 * Discord's own CDN, not our /files proxy: this image is theirs and we
	 * never downloaded it. Omitted when the account has no custom avatar,
	 * rather than guessing at the default-avatar shard.
	 */
	if (!o.avatar.empty() && !o.author_id.empty())
		s.avatar_url = "https://cdn.discordapp.com/avatars/" +
			       o.author_id + "/" + o.avatar + ".png";
	return s;
}

DiscordForwarder::ReplyInfo
DiscordForwarder::resolve_reply(const ForwardMessage &fm)
{
	ReplyInfo ri;
	if (fm.reply_to_msg_id == 0)
		return ri;
	int64_t qchat = fm.reply_to_chat_id != 0 ? fm.reply_to_chat_id : fm.chat_id;

	ri.chat_id = qchat;
	ri.message_id = fm.reply_to_msg_id;

	/*
	 * FIRST: did the replied message come FROM Discord?
	 *
	 * If a Discord user posted it and discordd bridged it into Telegram,
	 * then on Telegram it belongs to the bridge BOT -- so resolving it the
	 * ordinary way produces a card quoting the bot, with no link, because
	 * that Telegram message was never forwarded Telegram->Discord and so
	 * has no entry in the other direction's map. Going back across the
	 * bridge gives the real author and the real message instead.
	 */
	try {
		auto o = db_->getDiscordOrigin(qchat, fm.reply_to_msg_id);
		if (o) {
			ri.sender = discord_origin_sender(*o);
			/* Their own message, in the channel it actually lives
			 * in -- independent of which webhook we post through. */
			if (!o->guild_id.empty() && !o->channel_id.empty())
				ri.jump_url = "https://discord.com/channels/" +
					      o->guild_id + "/" + o->channel_id +
					      "/" + o->message_id;
			if (!o->author_id.empty()) {
				ri.mention = "<@" + o->author_id + ">";
				ri.mention_user_id = o->author_id;
			}
			ri.origin_channel_id = o->channel_id;
			ri.snippet = reply_preview(o->content);
			ri.ok = true;
			return ri;
		}
	} catch (const std::exception &e) {
		/* Fall through to the Telegram path: a lookup failure should
		 * degrade to the old card, not drop the preview entirely. */
		pr_warn(l_, "discord: discord-origin lookup failed: %s",
			e.what());
	}

	std::optional<QuotedMessage> q;
	try {
		q = db_->getQuotedMessage(qchat, fm.reply_to_msg_id);
	} catch (const std::exception &e) {
		pr_warn(l_, "discord: reply lookup failed: %s", e.what());
		return ri;
	}
	if (!q)
		return ri;

	ri.sender = resolve_sender(qchat, q->sender_id, q->sender_chat_id,
				   q->sender_name);
	/*
	 * Stamp the quoted author with the same reversible identifier the
	 * forwarded author carries, so a reader can tell exactly which Telegram
	 * user and message is being quoted. Omitted when no user owns it -- a
	 * channel post or an anonymous admin has no user id to encode, and
	 * "cx:AA:..." would assert one that does not exist.
	 */
	if (q->sender_id != 0)
		ri.sender.name = forwarded_author_name(ri.sender.name,
						       q->sender_id,
						       fm.reply_to_msg_id);
	ri.snippet = reply_preview(q->text);
	ri.ok = true;
	return ri;
}

std::string DiscordForwarder::reply_embed(const ReplyInfo &ri,
					  const std::string &jump_url) const
{
	/* An embed styled like a Discord reply: coloured bar, the replied
	 * author's name+avatar (name links to the message), and a text snippet. */
	std::string e = "\"embeds\":[{\"color\":" + std::to_string(kReplyColor) +
			",\"author\":{\"name\":\"" +
			json_escape(ri.sender.name) + "\"";
	if (!jump_url.empty())
		e += ",\"url\":\"" + json_escape(jump_url) + "\"";
	if (!ri.sender.avatar_url.empty())
		e += ",\"icon_url\":\"" + json_escape(ri.sender.avatar_url) + "\"";
	e += "}";
	/*
	 * ri.snippet is already discord-escaped and length-bounded by
	 * reply_preview(); here it only needs JSON encoding.
	 *
	 * The mention deliberately does NOT go in here. Discord never notifies
	 * for a mention inside an embed -- verified against the API: the same
	 * id in an embed description comes back with an empty `mentions` array,
	 * while in `content` with an explicit allowance it resolves. So the
	 * mention lives in the message content (add_reply_preview) and the
	 * embed carries only the quoted text.
	 */
	if (!ri.snippet.empty())
		e += ",\"description\":\"" + json_escape(ri.snippet) + "\"";
	e += "}]";
	return e;
}

DiscordForwarder::WebhookInfo
DiscordForwarder::webhook_info(const std::string &webhook_url, LaneResult &lr)
{
	{
		std::lock_guard<std::mutex> lk(webhook_info_mtx_);
		auto it = webhook_info_.find(webhook_url);
		if (it != webhook_info_.end())
			return it->second;
	}

	WebhookInfo wi;
	DiscordResponse r = client_.get(webhook_url);
	if (r.limited()) {
		lr = limit_of(r);
		return wi;
	}
	if (!r.ok()) {
		/* Transient failure: don't cache, so it is retried next time. */
		pr_warn(l_, "discord: webhook info GET failed (status=%ld)", r.status);
		return wi;
	}
	wi.guild_id = json_str_field(r.body, "guild_id");
	wi.channel_id = json_str_field(r.body, "channel_id");
	{
		std::lock_guard<std::mutex> lk(webhook_info_mtx_);
		webhook_info_[webhook_url] = wi;
	}
	return wi;
}

std::string DiscordForwarder::reply_jump_url(const std::string &webhook_url,
					     int64_t reply_chat_id,
					     int64_t reply_msg_id,
					     LaneResult &lr)
{
	/* The replied message's Discord id in this same webhook's channel. */
	std::string msg_id;
	try {
		auto sent = db_->getSentMessages(reply_chat_id, reply_msg_id, nullptr);
		for (const auto &s : sent) {
			if (s.webhook_url != webhook_url)
				continue;
			if (s.kind == "text") {
				msg_id = s.discord_message_id; /* prefer the text part */
				break;
			}
			if (msg_id.empty())
				msg_id = s.discord_message_id;
		}
	} catch (const std::exception &e) {
		pr_warn(l_, "discord: reply target lookup failed: %s", e.what());
		return std::string();
	}
	if (msg_id.empty())
		return std::string(); /* replied message wasn't forwarded here */

	WebhookInfo wi = webhook_info(webhook_url, lr);
	if (!wi.ok())
		return std::string();
	return "https://discord.com/channels/" + wi.guild_id + "/" +
	       wi.channel_id + "/" + msg_id;
}

LaneResult DiscordForwarder::add_reply_preview(const std::string &webhook_url,
					       const Sender &s,
					       const ReplyInfo &ri,
					       std::vector<Request> &reqs)
{
	LaneResult lr;
	/* Own message, empty content + the reply embed, so the caller's next
	 * post to the same webhook lands below it. Not tracked: it mirrors
	 * another, still-present message. Jump link is per-channel. */
	/* A Discord-origin reply already knows its link absolutely; only a
	 * Telegram-origin one has to be resolved per webhook. */
	const std::string jump =
		!ri.jump_url.empty()
			? ri.jump_url
			: reply_jump_url(webhook_url, ri.chat_id, ri.message_id,
					 lr);
	if (lr.limited)
		return lr;
	std::string embed = reply_embed(ri, jump);
	/*
	 * The mention is the content of this preview message, which is what
	 * makes it notify; the quoted card follows underneath it.
	 *
	 * Notify exactly once. The chat may mirror to several webhooks, and
	 * each posts its own preview; only the one landing in the channel
	 * the origin message lives in allows the ping. Everywhere else the
	 * same mention renders silently. An empty origin channel cannot
	 * double-notify: no origin row means no author to ping at all.
	 */
	std::string ping = ri.mention_user_id;
	if (!ri.origin_channel_id.empty()) {
		const WebhookInfo wi = webhook_info(webhook_url, lr);
		if (lr.limited)
			return lr;
		if (wi.channel_id != ri.origin_channel_id)
			ping.clear();
	}
	reqs.push_back({ Request::Op::Preview, webhook_url,
			 build_payload(s, ri.mention, embed, ping), "",
			 nullptr });
	return lr;
}

std::string DiscordForwarder::build_payload(const Sender &s,
					    const std::string &content,
					    const std::string &embed,
					    const std::string &ping_user_id) const
{
	std::string p = "{\"username\":\"" + json_escape(s.name) + "\"";
	if (!s.avatar_url.empty())
		p += ",\"avatar_url\":\"" + json_escape(s.avatar_url) + "\"";
	p += ",\"content\":\"" + json_escape(content) + "\"";
	/*
	 * parse:[] stays, and it is the important half: forwarded text is
	 * written by anyone in the Telegram group, so @everyone, @here, roles
	 * and stray <@id> tokens in a relayed message must never notify.
	 * `users` is an allowlist of exactly the one account this bridge chose
	 * to address -- the author of the message being replied to -- so the
	 * ping is narrow by construction rather than a blanket opening.
	 */
	if (ping_user_id.empty()) {
		p += ",\"allowed_mentions\":{\"parse\":[]}";
	} else {
		p += ",\"allowed_mentions\":{\"parse\":[],\"users\":[\"" +
		     json_escape(ping_user_id) + "\"]}";
	}
	if (!embed.empty())
		p += "," + embed;
	p += "}";
	return p;
}

void DiscordForwarder::enqueue(DiscordJob j, Builder build, bool force)
{
	const std::string label = label_of(j);
	DiscordJournal::Ref e = DiscordJournal::entry(std::move(j));
	WebhookLanes::Item it = lane_job(e, std::move(build));
	if (!lanes_.post(it.key, it.what, std::move(it.job), force)) {
		pr_warn(l_, "discord: %s dropped: the webhook's queue is full"
			" or the daemon is stopping", label.c_str());
		return;
	}
	journal_.add(e);
}

WebhookLanes::Item DiscordForwarder::lane_job(DiscordJournal::Ref e,
					      Builder build)
{
	struct State {
		Builder			build;
		std::vector<Request>	reqs;
		size_t			next = 0;
		bool			built = false;
	};
	auto st = std::make_shared<State>();
	st->build = std::move(build);
	/* Its preview was sent by an earlier run. */
	const bool skip_preview = e->job.preview_done;
	auto step = [this, st, e, skip_preview] {
		if (!st->built) {
			st->reqs.clear();
			LaneResult r = st->build(st->reqs);
			if (r.limited)
				return r;
			if (skip_preview && !st->reqs.empty() &&
			    st->reqs[0].op == Request::Op::Preview)
				st->reqs.erase(st->reqs.begin());
			st->built = true;
		}
		return send(e, st->reqs, st->next);
	};
	/* However the job ends, its row has to go, or every start would run
	 * it again. */
	return { e->job.webhook_url, label_of(e->job), [this, step, e] {
			LaneResult r;
			try {
				r = step();
			} catch (...) {
				journal_.ended(e);
				throw;
			}
			if (!r.limited)
				journal_.ended(e);
			return r;
		} };
}

void DiscordForwarder::resume(std::vector<DiscordJournal::Ref> stored)
{
	std::vector<WebhookLanes::Item> items;
	items.reserve(stored.size());
	for (auto &e : stored) {
		try {
			items.push_back(lane_job(e, builder_of(e->job)));
		} catch (const std::exception &ex) {
			pr_error(l_, "discord: dropped %s: its stored job is"
				 " unreadable: %s", label_of(e->job).c_str(),
				 ex.what());
			journal_.ended(e);
		}
	}
	lanes_.resume(std::move(items));
}

DiscordForwarder::Builder DiscordForwarder::builder_of(const DiscordJob &job)
{
	const nlohmann::json j = nlohmann::json::parse(job.payload);
	const std::string url = job.webhook_url;
	const int64_t chat_id = job.chat_id, message_id = job.message_id;

	if (job.op == "text" || job.op == "media") {
		const DiscordWebhook hook{ chat_id, url, j.at("types") };
		Builder build;
		if (job.op == "text") {
			build = [this, fm = message_of(job, j),
				 hook](std::vector<Request> &reqs) {
				return build_text(fm, hook, reqs);
			};
		} else {
			PendingMedia pm{};
			pm.sender_id = j.at("sender_id");
			pm.sender_chat_id = j.at("sender_chat_id");
			pm.sender_name = j.at("sender_name");
			pm.reply_to_chat_id = j.at("reply_to_chat_id");
			pm.reply_to_msg_id = j.at("reply_to_msg_id");
			pm.has_caption = j.at("has_caption");
			pm.type = j.at("type");
			const uint64_t files_id = j.at("files_id");
			build = [this, chat_id, message_id, pm, files_id,
				 hook](std::vector<Request> &reqs) {
				return build_media(chat_id, message_id, pm,
						   files_id, hook, reqs);
			};
		}
		/* A crash can come between the post and the delete of its
		 * row: do not post what is recorded as posted. */
		return [this, build, url, chat_id, message_id,
			op = job.op](std::vector<Request> &reqs) {
			try {
				for (const auto &s : db_->getSentMessages(
					     chat_id, message_id, op.c_str()))
					if (s.webhook_url == url)
						return LaneResult();
			} catch (const std::exception &e) {
				/* Rather twice than never. */
				pr_warn(l_, "discord: lookup of a resumed post"
					" failed: %s", e.what());
			}
			return build(reqs);
		};
	}

	const bool strays = j.at("strays");
	if (job.op == "edit")
		return [this, fm = message_of(job, j), url,
			strays](std::vector<Request> &reqs) {
			build_edit(fm, url, webhooks_for(fm.chat_id), strays,
				   reqs);
			return LaneResult();
		};
	return [this, chat_id, message_id, url,
		strays](std::vector<Request> &reqs) {
		build_tombstones(chat_id, message_id, url,
				 webhooks_for(chat_id), strays, reqs);
		return LaneResult();
	};
}

/* Send @reqs from @next on; a rate limited one stays the next. */
LaneResult DiscordForwarder::send(const DiscordJournal::Ref &e,
				  std::vector<Request> &reqs, size_t &next)
{
	while (next < reqs.size()) {
		/* A copy: posted() may add to reqs. */
		const Request rq = reqs[next];
		const bool post = rq.op == Request::Op::Preview ||
				  rq.op == Request::Op::Post;
		DiscordResponse r =
			post ? client_.post_json(rq.url, rq.payload)
			     : client_.patch_json(rq.url, rq.discord_id,
						  rq.payload);
		if (r.limited())
			return limit_of(r);
		next++;
		if (!r.ok()) {
			const char *name =
				rq.op == Request::Op::Preview ? "reply preview POST"
				: rq.op == Request::Op::Post  ? "webhook POST"
				: rq.op == Request::Op::Edit  ? "edit PATCH"
							      : "delete PATCH";
			std::string detail = r.status ? r.body.substr(0, 200)
						      : r.error;
			pr_warn(l_, "discord: %s failed (status=%ld): %s", name,
				r.status, detail.c_str());
		}
		if (rq.op == Request::Op::Post && !r.message_id.empty())
			posted(e->job.chat_id, e->job.message_id, rq,
			       r.message_id, reqs);
		if (rq.op == Request::Op::Preview)
			journal_.previewDone(e);
		if (rq.op == Request::Op::Tombstone) {
			/* Deletion is terminal: drop the tracking row so
			 * nothing edits or re-tombstones the message later. */
			try {
				db_->deleteSentMessage(e->job.chat_id,
						       e->job.message_id,
						       rq.discord_id);
			} catch (const std::exception &ex) {
				pr_warn(l_, "discord: delete tracking row"
					" failed: %s", ex.what());
			}
		}
	}
	return {};
}

/* Remember the Discord message so a later Telegram edit or delete can find
 * it (the content is re-derived, not stored). */
void DiscordForwarder::posted(int64_t chat_id, int64_t message_id,
			      const Request &rq, const std::string &discord_id,
			      std::vector<Request> &reqs)
{
	try {
		db_->recordSentMessage(chat_id, message_id, rq.url, discord_id,
				       rq.kind);
	} catch (const std::exception &e) {
		pr_warn(l_, "discord: record sent-message failed: %s", e.what());
		return;
	}
	/*
	 * The message may have been deleted since this was queued. Its
	 * tombstone job is normally right behind; but none was queued if the
	 * chat had lost its webhooks by then. Tombstone the copy just posted;
	 * the job then finds no row.
	 */
	bool deleted;
	{
		std::lock_guard<std::mutex> lk(media_mtx_);
		deleted = recent_deletes_.contains(chat_id, message_id,
						   now_epoch());
	}
	if (deleted) {
		pr_info(l_, "discord: chat_id=%lld msg_id=%lld was deleted"
			" before it was posted; tombstoning it",
			(long long)chat_id, (long long)message_id);
		build_tombstones(chat_id, message_id, rq.url, {}, false, reqs);
	}
}

void DiscordForwarder::forward(const ForwardMessage &fm)
{
	std::vector<DiscordWebhook> hooks = webhooks_for(fm.chat_id);
	if (hooks.empty())
		return;

	/*
	 * Loop guard. This message may itself be a Discord message that
	 * discordd just delivered into the chat; mirroring it back would echo
	 * it into the very channel it came from. discordd's own guard (it
	 * ignores webhook-authored messages) stops the cycle from running
	 * away, but only this check stops the duplicate being posted at all.
	 */
	if (is_bridge_bot(fm.sender_id)) {
		pr_debug(l_,
			 "discord: not mirroring message %lld from bridge bot %lld",
			 (long long)fm.message_id, (long long)fm.sender_id);
		return;
	}

	std::lock_guard<std::mutex> lk(media_mtx_);
	if (fm.has_file) {
		/* Remember this live media message; its file forwards once
		 * stored (on_media_stored). Sweep stale entries opportunistically. */
		sweep_pending_locked(now_epoch());
		pending_media_[{ fm.chat_id, fm.message_id }] = PendingMedia{
			now_epoch() + media_ttl_, fm.sender_id,
			fm.sender_chat_id, fm.sender_name,
			fm.reply_to_chat_id, fm.reply_to_msg_id,
			!fm.text.empty(), forward_kind_type(fm.kind) };
	}

	/* A caption/quote (if any) is sent now; the media (if any) follows. */
	for (const auto &hook : hooks) {
		nlohmann::json j = to_json(fm);
		j["types"] = hook.types;
		enqueue({ 0, hook.webhook_url, "text", fm.chat_id,
			  fm.message_id, false, dump(j) },
			[this, fm, hook](std::vector<Request> &reqs) {
				return build_text(fm, hook, reqs);
			});
	}
}

LaneResult DiscordForwarder::build_text(const ForwardMessage &fm,
					const DiscordWebhook &hook,
					std::vector<Request> &reqs)
{
	/*
	 * Each webhook gets the parts its flags take, so two webhooks may get
	 * different content. One that gets nothing here (a media message with
	 * no caption, an empty service message, every part filtered out) but
	 * takes the media gets the reply preview from build_media, right
	 * before the media, so it stays above it.
	 */
	const std::string content = render_text_parts(fm, hook.types);
	/* The queue can be long: a webhook switched off meanwhile gets no
	 * more posts. */
	if (content.empty() || !still_enabled(fm.chat_id, hook.webhook_url))
		return {};

	ReplyInfo ri = resolve_reply(fm);
	Sender s = resolve_sender(fm.chat_id, fm.sender_id, fm.sender_chat_id,
				  fm.sender_name);
	/* Stamp the author with the reversible (cx:user:message) identifier. */
	s.name = forwarded_author_name(s.name, fm.sender_id, fm.message_id);

	/* The replied-message preview goes first (own message), so the reply
	 * text lands below it -- Discord draws content above embeds, so they
	 * cannot share one message. Jump link is per-channel. */
	if (ri.ok) {
		LaneResult r = add_reply_preview(hook.webhook_url, s, ri, reqs);
		if (r.limited)
			return r;
	}
	pr_info(l_, "discord: forwarding chat_id=%lld msg_id=%lld (%s%s)",
		(long long)fm.chat_id, (long long)fm.message_id,
		fm.kind.empty() ? "text" : fm.kind.c_str(),
		ri.ok ? "+reply" : "");
	reqs.push_back({ Request::Op::Post, hook.webhook_url,
			 build_payload(s, content, std::string()), "", "text" });
	return {};
}

void DiscordForwarder::forward_edit(const ForwardMessage &fm)
{
	const std::vector<DiscordWebhook> hooks = webhooks_for(fm.chat_id);
	/* Its original was never mirrored (see forward), so neither is this. */
	if (hooks.empty() || is_bridge_bot(fm.sender_id))
		return;
	/* For the journal's order, which has to be the lane's. */
	std::lock_guard<std::mutex> lk(media_mtx_);
	for (size_t i = 0; i < hooks.size(); i++) {
		const std::string &url = hooks[i].webhook_url;
		nlohmann::json j = to_json(fm);
		j["strays"] = i == 0;
		enqueue({ 0, url, "edit", fm.chat_id, fm.message_id, false,
			  dump(j) },
			[this, fm, url, hooks, i](std::vector<Request> &reqs) {
				build_edit(fm, url, hooks, i == 0, reqs);
				return LaneResult();
			});
	}
}

void DiscordForwarder::build_edit(const ForwardMessage &fm,
				  const std::string &url,
				  const std::vector<DiscordWebhook> &hooks,
				  bool strays, std::vector<Request> &reqs)
{
	std::vector<SentMessage> sent;
	try {
		sent = db_->getSentMessages(fm.chat_id, fm.message_id, "text");
	} catch (const std::exception &e) {
		pr_warn(l_, "discord: edit lookup failed: %s", e.what());
		return;
	}

	/* Each message is re-rendered with the flags of the webhook it went
	 * to, so an edit shows only the parts that webhook takes. */
	const std::vector<DiscordWebhook> now = webhooks_for(fm.chat_id);
	for (const auto &s : sent) {
		if (!covers(url, hooks, strays, s.webhook_url))
			continue;
		std::string content =
			render_text_parts(fm, types_of(now, s.webhook_url));
		if (content.empty())
			continue; /* edited to empty -> leave it as-is */
		reqs.push_back({ Request::Op::Edit, s.webhook_url,
				 edit_payload(content), s.discord_message_id,
				 nullptr });
	}
	if (!reqs.empty())
		pr_info(l_, "discord: editing chat_id=%lld msg_id=%lld"
			" (%zu message(s))", (long long)fm.chat_id,
			(long long)fm.message_id, reqs.size());
}

void DiscordForwarder::forward_delete(int64_t chat_id, int64_t message_id)
{
	const std::vector<DiscordWebhook> hooks = webhooks_for(chat_id);
	/*
	 * Media of a deleted message is not queued any more. What is already
	 * queued is posted and then tombstoned, as if there had been no
	 * queue: these jobs are behind it. They are queued even in a full
	 * lane, or the message would stay up as if never deleted.
	 */
	std::lock_guard<std::mutex> lk(media_mtx_);
	pending_media_.erase({ chat_id, message_id });
	recent_deletes_.mark(chat_id, message_id, now_epoch());
	for (size_t i = 0; i < hooks.size(); i++) {
		const std::string &url = hooks[i].webhook_url;
		enqueue({ 0, url, "delete", chat_id, message_id, false,
			  dump({ { "strays", i == 0 } }) },
			[this, chat_id, message_id, url, hooks, i]
			(std::vector<Request> &reqs) {
				build_tombstones(chat_id, message_id, url,
						 hooks, i == 0, reqs);
				return LaneResult();
			}, true);
	}
}

void DiscordForwarder::build_tombstones(int64_t chat_id, int64_t message_id,
					const std::string &url,
					const std::vector<DiscordWebhook> &hooks,
					bool strays, std::vector<Request> &reqs)
{
	std::vector<SentMessage> sent;
	try {
		sent = db_->getSentMessages(chat_id, message_id, nullptr);
	} catch (const std::exception &e) {
		pr_warn(l_, "discord: delete lookup failed: %s", e.what());
		return;
	}
	sent.erase(std::remove_if(sent.begin(), sent.end(),
				  [&](const SentMessage &s) {
					  return !covers(url, hooks, strays,
							 s.webhook_url);
				  }),
		   sent.end());
	if (sent.empty())
		return; /* nothing forwarded here */

	/*
	 * Re-derive what each part originally showed from the (still-present)
	 * source message row, so the tombstone keeps the message rather than
	 * blanking it. The content is not stored on the tracking row; it is
	 * rebuilt exactly as the forward path built it:
	 *   text  part = message text (the reply embed, if any, stays untouched)
	 *   media part = the media link (empty for an image, whose embed stays)
	 */
	std::string text_content, media_content;
	unsigned text_bit = FWD_TEXT; /* the bit the text follows */
	try {
		auto mf = db_->getMessageForward(chat_id, message_id);
		if (mf) {
			text_content = discord_escape(mf->text);
			text_bit = forward_text_type(mf->content_type,
						     mf->file_id.has_value());

			if (mf->file_id) {
				auto fi = db_->getFileInfo(*mf->file_id);
				if (fi && fi->on_disk &&
				    !is_image(fi->file_type, fi->ext))
					media_content = media_url(*mf->file_id);
			}
		}
	} catch (const std::exception &e) {
		pr_warn(l_, "discord: delete re-render failed: %s", e.what());
	}

	pr_info(l_, "discord: tombstoning deleted chat_id=%lld msg_id=%lld "
		"(%zu message(s))", (long long)chat_id, (long long)message_id,
		sent.size());
	/* A webhook whose flags leave the text out shows no text in its
	 * tombstone either. */
	const std::vector<DiscordWebhook> now = webhooks_for(chat_id);
	for (const auto &s : sent) {
		const bool text_shown =
			(types_of(now, s.webhook_url) & text_bit) != 0;
		const std::string &orig = s.kind == "media" ? media_content
					: text_shown        ? text_content
							    : std::string();
		/* Prepend a bold "(Deleted)" to the original content, then re-fit
		 * it into Discord's 2000-char limit (the self-contained bold prefix
		 * is kept, the tail trimmed). orig is already discord-escaped (text)
		 * or a bare URL (media); the "**(Deleted)**" markdown is intentional. */
		std::string content = truncate_escaped("**(Deleted)**\n\n" + orig, 2000);
		reqs.push_back({ Request::Op::Tombstone, s.webhook_url,
				 edit_payload(content), s.discord_message_id,
				 nullptr });
	}
}

void DiscordForwarder::on_media_stored(int64_t chat_id, int64_t message_id,
				       uint64_t files_id)
{
	/* Held until the jobs are queued, so a delete gets behind them. */
	std::lock_guard<std::mutex> lk(media_mtx_);
	auto it = pending_media_.find({ chat_id, message_id });
	if (it == pending_media_.end())
		return; /* not a live message (e.g. backfill) -> ignore */
	const PendingMedia pm = it->second;
	pending_media_.erase(it);
	/* Deleted after its entry was made (forward_delete erases the entry
	 * too; this covers a delete marked first). */
	if (recent_deletes_.contains(chat_id, message_id, now_epoch()))
		return;

	/* Only the webhooks that take this type of media. */
	for (const auto &hook : hooks_taking(webhooks_for(chat_id), pm.type)) {
		nlohmann::json j = {
			{ "sender_id", pm.sender_id },
			{ "sender_chat_id", pm.sender_chat_id },
			{ "sender_name", pm.sender_name },
			{ "reply_to_chat_id", pm.reply_to_chat_id },
			{ "reply_to_msg_id", pm.reply_to_msg_id },
			{ "has_caption", pm.has_caption },
			{ "type", pm.type },
			{ "types", hook.types },
			{ "files_id", files_id },
		};
		enqueue({ 0, hook.webhook_url, "media", chat_id, message_id,
			  false, dump(j) },
			[this, chat_id, message_id, pm, files_id, hook]
			(std::vector<Request> &reqs) {
				return build_media(chat_id, message_id, pm,
						   files_id, hook, reqs);
			});
	}
}

LaneResult DiscordForwarder::build_media(int64_t chat_id, int64_t message_id,
					 const PendingMedia &pm,
					 uint64_t files_id,
					 const DiscordWebhook &hook,
					 std::vector<Request> &reqs)
{
	if (!still_enabled(chat_id, hook.webhook_url))
		return {};
	std::optional<FileInfo> fi;
	try {
		fi = db_->getFileInfo(files_id);
	} catch (const std::exception &e) {
		pr_warn(l_, "discord: file lookup failed: %s", e.what());
		return {};
	}
	if (!fi || !fi->on_disk)
		return {}; /* no servable bytes (too large / metadata only) */

	std::string url = media_url(files_id);
	if (url.empty())
		return {}; /* no public URL configured */

	Sender s = resolve_sender(chat_id, pm.sender_id, pm.sender_chat_id,
				  pm.sender_name);
	/* Same author stamp as the text path, keyed to this same message id. */
	s.name = forwarded_author_name(s.name, pm.sender_id, message_id);

	/* If this media is a reply with no caption, its preview was not posted by
	 * build_text; add it here, right before the media, so it stays
	 * above it. (A captioned reply already showed the preview in the text
	 * message.) Both being requests of this one job keeps them ordered.
	 *
	 * A webhook that does not take text never got the caption, nor the
	 * preview that goes with it, so it is owed the preview here too. */
	const bool preview_due = !pm.has_caption || !(hook.types & FWD_TEXT);
	bool replied = false;
	if (pm.reply_to_msg_id != 0 && preview_due) {
		ForwardMessage q{};
		q.chat_id = chat_id;
		q.reply_to_chat_id = pm.reply_to_chat_id;
		q.reply_to_msg_id = pm.reply_to_msg_id;
		const ReplyInfo ri = resolve_reply(q);
		replied = ri.ok;
		if (ri.ok) {
			LaneResult r = add_reply_preview(hook.webhook_url, s,
							 ri, reqs);
			if (r.limited)
				return r;
		}
	}

	std::string content, embed;
	if (is_image(fi->file_type, fi->ext))
		embed = "\"embeds\":[{\"image\":{\"url\":\"" +
			json_escape(url) + "\"}}]";
	else
		content = url; /* video auto-embeds; documents render as a link */

	pr_info(l_, "discord: forwarding media chat_id=%lld msg_id=%lld (%s%s)",
		(long long)chat_id, (long long)message_id,
		fi->file_type.c_str(), replied ? "+reply" : "");
	reqs.push_back({ Request::Op::Post, hook.webhook_url,
			 build_payload(s, content, embed), "", "media" });
	return {};
}

void DiscordForwarder::sweep_pending_locked(int64_t now)
{
	for (auto it = pending_media_.begin(); it != pending_media_.end();) {
		if (it->second.deadline <= now)
			it = pending_media_.erase(it);
		else
			++it;
	}
}

} /* namespace tgloggerd */
