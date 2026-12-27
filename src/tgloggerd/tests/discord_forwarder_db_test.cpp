// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Copyright (C) 2026 Alviro Iskandar Setiawan <alviro.iskandar@gnuweeb.org>
 */
/*
 * discord_forwarder_db_test -- what DiscordForwarder does while Discord
 * rate limits a webhook, and across a restart: a real forwarder posting to a stand-in for
 * Discord on loopback, against a throwaway MySQL with every migration
 * applied (TGL_TEST_MYSQL_*). Skipped (exit 77) when TGL_TEST_MYSQL_HOST
 * is unset.
 */
#include <tgloggerd/DiscordForwarder.hpp>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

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

static std::string env(const char *k, const char *def = "")
{
	const char *v = std::getenv(k);
	return v ? v : def;
}

/*
 * Stands in for Discord. The webhook /<name> does the next `pass` requests
 * that create or edit a message, answers the `limit` after them with a 429
 * (or a 503, when @answer is one) and does the others; did() is the trace
 * of the done ones, "+text" for a post ("+[image]" for one showing an
 * image), "~text" for an edit and "^text" for a reply preview quoting text.
 */
class FakeDiscord {
public:
	FakeDiscord(void)
	{
		fd_ = socket(AF_INET, SOCK_STREAM, 0);
		sockaddr_in a{};
		a.sin_family = AF_INET;
		a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		socklen_t n = sizeof(a);
		if (bind(fd_, (sockaddr *)&a, n) || listen(fd_, 64) ||
		    getsockname(fd_, (sockaddr *)&a, &n)) {
			perror("stand-in for Discord");
			exit(1);
		}
		port_ = ntohs(a.sin_port);
		thr_ = std::thread([this] { serve(); });
	}
	~FakeDiscord(void)
	{
		shutdown(fd_, SHUT_RDWR);
		thr_.join();
		close(fd_);
	}

	std::string url(const std::string &name) const
	{
		return "http://127.0.0.1:" + std::to_string(port_) + "/" + name;
	}
	void limit(const std::string &name, int times,
		   const std::string &answer = "", int pass = 0)
	{
		std::lock_guard<std::mutex> lk(m_);
		pass_[name] = pass;
		limit_[name] = times;
		answer_[name] = answer;
	}
	/* Take @ms for each request that is not refused. */
	void slow(const std::string &name, int ms)
	{
		std::lock_guard<std::mutex> lk(m_);
		slow_[name] = ms;
	}
	/* How many requests were started that are not refused. */
	int taken(const std::string &name)
	{
		std::lock_guard<std::mutex> lk(m_);
		return taken_[name];
	}
	std::string did(const std::string &name)
	{
		std::lock_guard<std::mutex> lk(m_);
		return did_[name];
	}
	int refused(const std::string &name)
	{
		std::lock_guard<std::mutex> lk(m_);
		return refused_[name];
	}

private:
	static std::string field(const std::string &body, const char *key)
	{
		const std::string k = std::string("\"") + key + "\":\"";
		size_t p = body.find(k);
		if (p == std::string::npos)
			return "";
		p += k.size();
		return body.substr(p, body.find('"', p) - p);
	}

	std::string answer(const std::string &method, const std::string &path,
			   const std::string &body)
	{
		const std::string name =
			path.substr(1, path.find_first_of("/?", 1) - 1);
		if (method == "GET")
			return "200 OK\r\n\r\n{\"channel_id\":\"2\","
			       "\"guild_id\":\"1\"}";
		std::unique_lock<std::mutex> lk(m_);
		if (pass_[name] > 0) {
			pass_[name]--;
		} else if (limit_[name] > 0) {
			limit_[name]--;
			refused_[name]++;
			if (answer_[name].compare(0, 4, "503 ") == 0)
				return answer_[name];
			return "429 Too Many Requests\r\n" +
			       (answer_[name].empty()
					? "\r\n{\"message\": \"limited\","
					  " \"retry_after\": 0.01,"
					  " \"global\": false}"
					: answer_[name]);
		}
		taken_[name]++;
		if (slow_[name]) {
			const int ms = slow_[name];
			lk.unlock();
			std::this_thread::sleep_for(milliseconds(ms));
			lk.lock();
		}
		std::string c = field(body, "content");
		const std::string quoted = field(body, "description");
		const size_t del = c.find("**(Deleted)**\\n\\n");
		if (del == 0)
			c = "deleted:" + c.substr(17);
		if (body.find("\"image\":") != std::string::npos)
			c += "[image]";
		did_[name] += (method == "PATCH" ? "~" + c
			       : quoted.empty()  ? "+" + c
						 : "^" + quoted) + " ";
		return "200 OK\r\n\r\n{\"id\":\"" + std::to_string(++id_) +
		       "\"}";
	}

	void serve(void)
	{
		int c;
		while ((c = accept(fd_, nullptr, nullptr)) >= 0) {
			std::string in;
			char buf[4096];
			size_t head = std::string::npos, len = 0;
			ssize_t n;
			while (head == std::string::npos ||
			       in.size() < head + 4 + len) {
				if ((n = read(c, buf, sizeof(buf))) <= 0)
					break;
				in.append(buf, (size_t)n);
				head = in.find("\r\n\r\n");
				size_t p = in.find("Content-Length: ");
				if (head != std::string::npos && p < head)
					len = strtoul(in.c_str() + p + 16,
						      nullptr, 10);
			}
			if (head != std::string::npos) {
				const size_t a = in.find(' ');
				const size_t b = in.find(' ', a + 1);
				const std::string out = "HTTP/1.0 " +
					answer(in.substr(0, a),
					       in.substr(a + 1, b - a - 1),
					       in.substr(head + 4));
				if (write(c, out.data(), out.size()) < 0)
					perror("write");
			}
			close(c);
		}
	}

	int				fd_;
	uint16_t			port_;
	std::thread			thr_;
	std::mutex			m_;
	std::map<std::string, int>	pass_, limit_, refused_, slow_,
					taken_;
	std::map<std::string, std::string> answer_, did_;
	int				id_ = 1000;
};

static const int64_t kChatA = -4242051, kChatB = -4242052, kChatAB = -4242053;

static const char *const kPhoto = "discord-forwarder-db-test";

static void cleanup(mysql::Database &raw)
{
	raw.execute("DELETE FROM telegram_files WHERE tg_file_id = ?",
		    { std::string(kPhoto) });
	for (int64_t c : { kChatA, kChatB, kChatAB }) {
		raw.execute("DELETE FROM telegram_discord_webhooks WHERE"
			    " telegram_chat_id = ?", { c });
		raw.execute("DELETE FROM telegram_discord_queue WHERE"
			    " telegram_chat_id = ?", { c });
		raw.execute("DELETE FROM telegram_discord_sent_messages WHERE"
			    " telegram_chat_id = ?", { c });
		raw.execute("DELETE FROM telegram_group_messages WHERE"
			    " chat_id = ?", { c });
		raw.execute("DELETE FROM `telegram_groups` WHERE id = ?", { c });
	}
}

static void hook(mysql::Database &raw, int64_t chat, const std::string &url)
{
	raw.execute("INSERT INTO telegram_discord_webhooks (telegram_chat_id,"
		    " telegram_chat_type, webhook_url, enabled, fwd_text,"
		    " fwd_photo) VALUES (?, 'group', ?, 1, 1, 1)", { chat, url });
}

/* How many Discord messages are recorded for a message. */
static int recorded(mysql::Database &raw, int64_t chat, int64_t id)
{
	auto r = raw.query("SELECT COUNT(*) FROM telegram_discord_sent_messages"
			   " WHERE telegram_chat_id = ? AND"
			   " telegram_message_id = ?", { chat, id });
	return std::atoi(r[0][0]->c_str());
}

/* How many jobs of chat B are stored, those whose preview is sent only. */
static int stored(mysql::Database &raw, bool previewed = false)
{
	auto r = raw.query("SELECT COUNT(*) FROM telegram_discord_queue WHERE"
			   " telegram_chat_id = ? AND preview_done >= ?",
			   { kChatB, (int64_t)previewed });
	return std::atoi(r[0][0]->c_str());
}

/* A message as the logger stores it and the forwarder is given it. */
static ForwardMessage message(DB &db, int64_t chat, int64_t id,
			      const std::string &text, int64_t reply_to = 0)
{
	models::GroupMessage m;
	m.chat_id = chat;
	m.message_id = id;
	m.date = 1700000000 + id;
	m.content.content_type = models::MessageContentType::Text;
	m.content.text = text;
	db.upsertGroupMessage(m);

	ForwardMessage fm;
	fm.chat_id = chat;
	fm.message_id = id;
	fm.sender_chat_id = chat;
	fm.sender_name = "Tester";
	fm.text = text;
	fm.kind = "text";
	fm.reply_to_msg_id = reply_to;
	return fm;
}

static ForwardMessage captioned(ForwardMessage fm)
{
	fm.kind = "photo";
	fm.has_file = true;
	return fm;
}

/* The id of a stored photo. */
static uint64_t photo(mysql::Database &raw)
{
	raw.execute("INSERT INTO telegram_files (tg_file_id, tg_unique_id,"
		    " file_type, file_ext, sha256, on_disk) VALUES"
		    " (?, ?, 'photo', 'jpg', UNHEX(SHA2(?, 256)), 1)",
		    { std::string(kPhoto), std::string(kPhoto),
		      std::string(kPhoto) });
	auto r = raw.query("SELECT id FROM telegram_files WHERE tg_file_id = ?",
			   { std::string(kPhoto) });
	return std::stoull(*r[0][0]);
}

template <typename F> static bool within(int ms, F f)
{
	const auto end = Clock::now() + milliseconds(ms);
	while (!f()) {
		if (Clock::now() > end)
			return false;
		std::this_thread::sleep_for(milliseconds(5));
	}
	return true;
}

/* Wait for the trace of @name to become @want, and show it if it does not. */
static bool traced(FakeDiscord &dc, const std::string &name,
		   const std::string &want)
{
	if (within(8000, [&] { return dc.did(name) == want; }))
		return true;
	printf("  %s did: %s\n  expected: %s\n", name.c_str(),
	       dc.did(name).c_str(), want.c_str());
	return false;
}

int main(void)
{
	if (env("TGL_TEST_MYSQL_HOST").empty()) {
		printf("TGL_TEST_MYSQL_HOST unset: skipped\n");
		return 77;
	}
	mysql::Config cfg;
	cfg.host = env("TGL_TEST_MYSQL_HOST");
	cfg.port = (uint16_t)std::atoi(env("TGL_TEST_MYSQL_PORT", "3306").c_str());
	cfg.user = env("TGL_TEST_MYSQL_USER", "root");
	cfg.password = env("TGL_TEST_MYSQL_PASSWORD");
	cfg.database = env("TGL_TEST_MYSQL_DB", "tgloggerd");
	cfg.pool_size = 4;

	DB db(cfg);
	mysql::Database raw(cfg);
	log_hd_t *log = pr_create_from_fp(stdout, PR_LOG_WARNING, false);
	FakeDiscord dc;
	const int kLong = 1000000;

	cleanup(raw);
	for (int64_t c : { kChatA, kChatB, kChatAB }) {
		models::Group g;
		g.id = c;
		g.title = "discord forwarder test";
		db.upsertGroup(g);
	}
	hook(raw, kChatA, dc.url("a"));
	hook(raw, kChatB, dc.url("b"));
	hook(raw, kChatAB, dc.url("one"));
	hook(raw, kChatAB, dc.url("two"));

	const uint64_t file = photo(raw);
	{
		DiscordForwarder fw(&db, log, 2, 3, 3600, "", "");
		fw.start();

		printf("a webhook limited for more than four tries:\n");
		dc.limit("a", 9);
		fw.forward(message(db, kChatA, 1, "m1"));
		fw.forward(message(db, kChatA, 2, "m2"));
		fw.forward(message(db, kChatA, 3, "m3"));
		CHECK(traced(dc, "a", "+m1 +m2 +m3 "),
		      "its posts are delivered, once each and in order");
		CHECK(within(2000, [&] { return recorded(raw, kChatA, 1) == 1 &&
						recorded(raw, kChatA, 3) == 1; }),
		      "and recorded, so an edit or delete finds them");

		printf("a limited reply:\n");
		fw.forward(message(db, kChatB, 1, "b1"));
		traced(dc, "b", "+b1 ");
		dc.limit("b", 6);
		fw.forward(message(db, kChatB, 2, "b2", 1));
		CHECK(traced(dc, "b", "+b1 ^b1 +b2 "),
		      "a limited preview is delivered too, above its reply");
		dc.limit("b", 6, "", 1);
		fw.forward(message(db, kChatB, 4, "b4", 1));
		CHECK(traced(dc, "b", "+b1 ^b1 +b2 ^b1 +b4 ") &&
		      dc.refused("b") == 12,
		      "a text limited after its preview does not repeat it");

		printf("while one webhook is held:\n");
		dc.limit("a", kLong);
		fw.forward(message(db, kChatA, 4, "m4"));
		ForwardMessage e = message(db, kChatA, 4, "m4-edited");
		fw.forward_edit(e);
		within(2000, [&] { return dc.refused("a") > 10; });
		fw.forward(message(db, kChatB, 3, "b3"));
		CHECK(traced(dc, "b", "+b1 ^b1 +b2 ^b1 +b4 +b3 "),
		      "another one still delivers");
		dc.limit("a", 0);
		CHECK(traced(dc, "a", "+m1 +m2 +m3 +m4 ~m4-edited "),
		      "an edit of a queued post follows it");
		dc.limit("a", kLong);
		fw.forward(message(db, kChatA, 5, "m5"));
		fw.forward_delete(kChatA, 5);
		dc.limit("a", 0);
		CHECK(traced(dc, "a", "+m1 +m2 +m3 +m4 ~m4-edited"
				      " +m5 ~deleted:m5 "),
		      "a delete of a queued post tombstones it");
		CHECK(within(2000, [&] { return !recorded(raw, kChatA, 5); }),
		      "and the deleted message's row is gone");

		printf("a delete in a chat with two webhooks, one held:\n");
		dc.limit("one", kLong);
		fw.forward(message(db, kChatAB, 1, "x"));
		traced(dc, "two", "+x ");
		fw.forward_delete(kChatAB, 1);
		CHECK(traced(dc, "two", "+x ~deleted:x "),
		      "the other webhook's copy is tombstoned at once");
		dc.limit("one", 0);
		CHECK(traced(dc, "one", "+x ~deleted:x "),
		      "the held one's when it is through");
		CHECK(within(2000, [&] { return !recorded(raw, kChatAB, 1); }),
		      "and no row is left");

		fw.forward(message(db, kChatAB, 2, "y"));
		traced(dc, "one", "+x ~deleted:x +y ");
		traced(dc, "two", "+x ~deleted:x +y ");
		within(2000, [&] { return recorded(raw, kChatAB, 2) == 2; });
		raw.execute("DELETE FROM telegram_discord_webhooks WHERE"
			    " webhook_url = ?", { dc.url("two") });
		fw.stop();
	}
	{
		/* Any base64 key of 16 bytes or more will do. */
		DiscordForwarder fw(&db, log, 2, 9, 3600, "http://files.test",
				    "dGVzdCBrZXksIG5vdCBhIHNlY3JldCE=");
		fw.start();

		printf("a photo with a caption, the webhook held:\n");
		std::string want = dc.did("b");
		dc.limit("b", kLong);
		fw.forward(captioned(message(db, kChatB, 21, "cap")));
		fw.on_media_stored(kChatB, 21, file);
		fw.forward(message(db, kChatB, 22, "next"));
		dc.limit("b", 0);
		CHECK(traced(dc, "b", want += "+cap +[image] +next "),
		      "its caption, itself, then the next message");

		printf("a photo without one, as a reply:\n");
		dc.limit("b", 6, "", 1);
		const int seen = dc.refused("b");
		ForwardMessage fm = captioned(message(db, kChatB, 23, "", 22));
		fw.forward(fm);
		fw.on_media_stored(kChatB, 23, file);
		CHECK(traced(dc, "b", want += "^next +[image] ") &&
		      dc.refused("b") == seen + 6,
		      "limited after its preview, does not repeat it");

		printf("a photo deleted while its caption and it are queued:\n");
		dc.limit("b", kLong);
		fw.forward(captioned(message(db, kChatB, 24, "gone")));
		fw.on_media_stored(kChatB, 24, file);
		fw.forward_delete(kChatB, 24);
		dc.limit("b", 0);
		CHECK(traced(dc, "b", want += "+gone ~deleted:gone +[image]"
					      " ~deleted: "),
		      "has both posts tombstoned");
		CHECK(within(2000, [&] { return !recorded(raw, kChatB, 24); }),
		      "and no row left");
		fw.forward(captioned(message(db, kChatB, 25, "late")));
		traced(dc, "b", want += "+late ");
		fw.forward_delete(kChatB, 25);
		fw.on_media_stored(kChatB, 25, file);
		traced(dc, "b", want += "~deleted:late ");
		fw.stop();
		CHECK(dc.did("b") == want,
		      "one stored after the delete is not posted");
	}
	{
		DiscordForwarder fw(&db, log, 2, 3, 1, "", "");
		fw.start();
		printf("a webhook no longer configured:\n");
		fw.forward_delete(kChatAB, 2);
		CHECK(traced(dc, "one", "+x ~deleted:x +y ~deleted:y ") &&
		      traced(dc, "two", "+x ~deleted:x +y ~deleted:y "),
		      "still gets the tombstone of what it was sent");

		printf("a limit with only a Retry-After header:\n");
		dc.limit("one", 1, "Retry-After: 1\r\n\r\n<html>limited</html>");
		const auto t0 = Clock::now();
		fw.forward(message(db, kChatAB, 3, "z"));
		traced(dc, "one", "+x ~deleted:x +y ~deleted:y +z ");
		CHECK(Clock::now() - t0 >= milliseconds(1000),
		      "is waited out");

		printf("a webhook switched off with two posts queued:\n");
		const std::string before = dc.did("a");
		dc.limit("a", kLong);
		const int seen = dc.refused("a");
		fw.forward(message(db, kChatA, 6, "m6"));
		fw.forward(message(db, kChatA, 7, "m7"));
		within(2000, [&] { return dc.refused("a") > seen; });
		raw.execute("DELETE FROM telegram_discord_webhooks WHERE"
			    " webhook_url = ?", { dc.url("a") });
		std::this_thread::sleep_for(milliseconds(1500));
		dc.limit("a", 0);
		traced(dc, "a", before + "+m6 ");
		std::this_thread::sleep_for(milliseconds(300));
		CHECK(dc.did("a") == before + "+m6 ",
		      "gets the one it was already being sent, not the other");

		printf("a full queue (3 jobs) and a stop:\n");
		fw.setStopWait(milliseconds(300));
		dc.limit("b", kLong, "\r\n{\"retry_after\": 60.0}");
		const auto t1 = Clock::now();
		for (int i = 10; i < 20; i++)
			fw.forward(message(db, kChatB, i, "q"));
		CHECK(Clock::now() - t1 < milliseconds(5000),
		      "forward() does not block on it");
		fw.stop();
		CHECK(Clock::now() - t1 < milliseconds(8000),
		      "stop() does not sit out the limit");
	}

	/* What the last block left queued is the first thing to resume. */
	const char *const kKey = "dGVzdCBrZXksIG5vdCBhIHNlY3JldCE=";
	std::string want = dc.did("b");
	printf("a start after that stop:\n");
	CHECK(stored(raw) == 3, "finds the three jobs stored");
	dc.limit("b", 0);
	{
		DiscordForwarder fw(&db, log, 2, 1, 3600, "", "");
		fw.start();
		CHECK(traced(dc, "b", want += "+q +q +q "),
		      "sends them, though they are more than the cap");
		CHECK(within(2000, [&] { return !stored(raw); }),
		      "and forgets them");
		fw.stop();
	}

	printf("a restart with every kind of job waiting:\n");
	{
		DiscordForwarder fw(&db, log, 2, 9, 3600, "http://files.test",
				    kKey);
		fw.setStopWait(milliseconds(100));
		fw.start();
		dc.limit("b", kLong, "", 1);
		fw.forward(message(db, kChatB, 30, "r", 1));
		ForwardMessage fm = message(db, kChatB, 31, "n\u00e9 *x*");
		fm.entities.push_back({ 0, 2, FmtEntity::Type::Bold, "" });
		fw.forward(fm);
		fm = message(db, kChatB, 31, "n2");
		fw.forward_edit(fm);
		fw.forward(message(db, kChatB, 32, "d"));
		fw.forward_delete(kChatB, 32);
		fw.forward(captioned(message(db, kChatB, 33, "pic")));
		fw.on_media_stored(kChatB, 33, file);
		CHECK(within(4000, [&] { return stored(raw) == 7 &&
						stored(raw, true) == 1; }),
		      "all are stored while they wait, as a crash needs");
		fw.stop();
		CHECK(dc.did("b") == (want += "^b1 ") && stored(raw) == 7,
		      "the stop sends and loses none");
	}
	dc.limit("b", 0);
	{
		DiscordForwarder fw(&db, log, 2, 9, 3600, "http://files.test",
				    kKey);
		fw.start();
		CHECK(traced(dc, "b", want += "+r +**n\u00e9** \\\\*x\\\\* ~n2 +d"
					      " ~deleted:d +pic +[image] "),
		      "the start sends all once, in order, the preview not"
		      " again");
		CHECK(within(2000, [&] { return !stored(raw); }) &&
		      recorded(raw, kChatB, 31) == 1 &&
		      recorded(raw, kChatB, 32) == 0 &&
		      recorded(raw, kChatB, 33) == 2, "and records it");

		printf("a job left behind although its post was sent:\n");
		dc.limit("b", kLong);
		fw.forward(message(db, kChatB, 34, "once"));
		within(4000, [&] { return stored(raw) == 1; });
		raw.execute("CREATE TABLE tgl_test_queue AS SELECT * FROM"
			    " telegram_discord_queue");
		dc.limit("b", 0);
		traced(dc, "b", want += "+once ");
		within(2000, [&] { return !stored(raw); });
		fw.stop();
		raw.execute("INSERT INTO telegram_discord_queue SELECT * FROM"
			    " tgl_test_queue");
		raw.execute("DROP TABLE tgl_test_queue");
		/* And one that cannot be read. */
		raw.execute("INSERT INTO telegram_discord_queue (endpoint_id,"
			    " op, telegram_chat_id, telegram_message_id,"
			    " payload) SELECT id, 'edit', ?, 34, '{}' FROM"
			    " discord_endpoints WHERE webhook_url = ?",
			    { kChatB, dc.url("b") });
	}
	{
		DiscordForwarder fw(&db, log, 2, 9, 3600, "", "");
		fw.setStopWait(milliseconds(100));
		fw.start();
		CHECK(within(2000, [&] { return !stored(raw); }) &&
		      dc.did("b") == want,
		      "is not sent again; an unreadable one is dropped");
		dc.limit("b", kLong);
		fw.forward(message(db, kChatB, 35, "old"));
		fw.stop();
	}
	dc.limit("b", 0);

	printf("a start that cannot read the queue:\n");
	raw.execute("RENAME TABLE telegram_discord_queue TO tgl_test_queue");
	{
		DiscordForwarder fw(&db, log, 2, 9, 3600, "", "");
		fw.start();
		const auto t0 = Clock::now();
		fw.forward(message(db, kChatB, 36, "new"));
		CHECK(Clock::now() - t0 < milliseconds(1000),
		      "does not hold up forward()");
		std::this_thread::sleep_for(milliseconds(1200));
		CHECK(dc.did("b") == want, "sends nothing");
		raw.execute("RENAME TABLE tgl_test_queue TO"
			    " telegram_discord_queue");
		CHECK(traced(dc, "b", want += "+old +new "),
		      "until it can; then the stored ones first");
		dc.limit("b", kLong);
		fw.setStopWait(milliseconds(100));
		fw.forward(message(db, kChatB, 37, "off"));
		fw.stop();
	}

	printf("a stop while a stored job's request is under way:\n");
	dc.limit("b", 0);
	{
		DiscordForwarder fw(&db, log, 2, 9, 3600, "", "");
		fw.start();
		traced(dc, "b", want += "+off ");
		within(2000, [&] { return !stored(raw); });
		dc.limit("b", kLong);
		fw.forward(message(db, kChatB, 38, "late"));
		CHECK(within(4000, [&] { return stored(raw) == 1; }),
		      "(it is stored)");
		dc.slow("b", 1000);
		const int before = dc.taken("b");
		dc.limit("b", 0);
		within(4000, [&] { return dc.taken("b") > before; });
		CHECK(dc.did("b") == want, "(Discord has not answered yet)");
		fw.setStopWait(milliseconds(100));
		fw.stop();
		CHECK(dc.did("b") == (want += "+late ") && !stored(raw),
		      "waits for it and forgets the job");
		dc.slow("b", 0);
	}

	printf("a stored job that fails for another reason:\n");
	{
		DiscordForwarder fw(&db, log, 2, 9, 3600, "", "");
		fw.start();
		dc.limit("b", kLong);
		fw.forward(message(db, kChatB, 39, "bad"));
		within(4000, [&] { return stored(raw) == 1; });
		dc.limit("b", 1, "503 Service Unavailable\r\n\r\n");
		CHECK(within(4000, [&] { return !stored(raw); }),
		      "is forgotten");
		fw.stop();
	}
	{
		DiscordForwarder fw(&db, log, 2, 9, 3600, "", "");
		fw.start();
		fw.forward(message(db, kChatB, 40, "after"));
		CHECK(traced(dc, "b", want += "+after "),
		      "and neither is sent by the next start");
		dc.limit("b", kLong);
		fw.setStopWait(milliseconds(100));
		fw.forward(message(db, kChatB, 41, "off"));
		fw.stop();
	}

	printf("a webhook switched off between stop and start:\n");
	CHECK(stored(raw) == 1, "with one job stored");
	raw.execute("DELETE FROM telegram_discord_webhooks WHERE"
		    " webhook_url = ?", { dc.url("b") });
	dc.limit("b", 0);
	{
		DiscordForwarder fw(&db, log, 2, 9, 3600, "", "");
		fw.start();
		CHECK(within(2000, [&] { return !stored(raw); }) &&
		      dc.did("b") == want, "gets nothing, and the job is gone");
	}

	cleanup(raw);
	pr_free(log);
	if (g_failures) {
		printf("%d check(s) failed\n", g_failures);
		return 1;
	}
	printf("all checks passed\n");
	return 0;
}
