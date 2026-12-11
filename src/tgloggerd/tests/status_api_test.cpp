// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Copyright (C) 2026 Alviro Iskandar Setiawan <alviro.iskandar@gnuweeb.org>
 */
/*
 * status_api_test -- GET /v1/status over a real InternalApi on loopback,
 * with a fake TDLib::status(): no TDLib client, no database.
 */
#include <tgloggerd/InternalApi.hpp>
#include <tgloggerd/StatusApi.hpp>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <mutex>
#include <chrono>
#include <vector>
#include <thread>
#include <future>
#include <condition_variable>
#include <random>
#include <string>

using namespace tgloggerd;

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

/* 32 bytes of 0x01, base64. */
static const char kKey[] = "AQEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQE=";

struct Reply {
	int		status = 0;
	std::string	body;
};

/* One HTTP/1.0 request; the server closes the connection after it. */
static Reply get(int port, const std::string &path, const std::string &auth)
{
	Reply r;
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0)
		return r;

	sockaddr_in a{};
	a.sin_family = AF_INET;
	a.sin_port = htons(static_cast<uint16_t>(port));
	a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (connect(fd, reinterpret_cast<sockaddr *>(&a), sizeof(a)) < 0) {
		close(fd);
		return r;
	}

	std::string req = "GET " + path + " HTTP/1.0\r\nHost: 127.0.0.1\r\n";
	if (!auth.empty())
		req += "Authorization: Bearer " + auth + "\r\n";
	req += "\r\n";
	if (write(fd, req.data(), req.size()) != (ssize_t)req.size()) {
		close(fd);
		return r;
	}

	std::string all;
	char buf[4096];
	ssize_t n;
	while ((n = read(fd, buf, sizeof(buf))) > 0)
		all.append(buf, static_cast<size_t>(n));
	close(fd);

	if (sscanf(all.c_str(), "HTTP/1.%*d %d", &r.status) != 1)
		r.status = 0;
	size_t p = all.find("\r\n\r\n");
	if (p != std::string::npos)
		r.body = all.substr(p + 4);
	return r;
}

int main(void)
{
	std::mutex mtx;
	TDLib::Status cur{ TDLib::State::Waiting, 1700000000 };
	blob::Counters pub;
	DbStatus dbs;

	InternalApi api(nullptr);
	registerStatusApi(api, [&] {
		std::lock_guard<std::mutex> lk(mtx);
		return cur;
	}, [&] {
		std::lock_guard<std::mutex> lk(mtx);
		return pub;
	}, [&] {
		std::lock_guard<std::mutex> lk(mtx);
		return dbs;
	});

	/*
	 * A route that holds its handler thread until released, as a fetch
	 * waiting on Telegram does; the API runs with one handler thread.
	 */
	std::mutex slow_mtx;
	std::condition_variable slow_cv;
	bool slow_release = false;
	int slow_entered = 0;
	api.route("GET", "/v1/slow", [&](const InternalApi::Request &) {
		std::unique_lock<std::mutex> lk(slow_mtx);
		slow_entered++;
		slow_cv.notify_all();
		slow_cv.wait_for(lk, std::chrono::seconds(30),
				 [&] { return slow_release; });
		return InternalApi::Response{};
	});

	/* A random high port; retry a few on a clash with another test. */
	std::mt19937 rng(static_cast<unsigned>(std::time(nullptr)) ^
			 static_cast<unsigned>(getpid()));
	int port = 0;
	for (int i = 0; i < 20 && !port; i++) {
		int p = 20000 + static_cast<int>(rng() % 40000);
		InternalApi::Config cfg;
		cfg.listen = "127.0.0.1:" + std::to_string(p);
		cfg.threads = 1;
		cfg.web_app_key = kKey;
		if (api.start(cfg) == 0)
			port = p;
	}
	if (!port) {
		printf("FAIL: could not bind a loopback port\n");
		return 1;
	}

	std::string bearer = InternalApi::deriveBearer(kKey);

	printf("GET /v1/status without the bearer\n");
	Reply r = get(port, "/v1/status", "");
	CHECK(r.status == 401, "answers 401");

	printf("GET /v1/status with a wrong bearer\n");
	r = get(port, "/v1/status", std::string(64, '0'));
	CHECK(r.status == 401, "answers 401");

	struct Case {
		TDLib::State	state;
		int64_t		since;
		int64_t		user_id;
		const char	*name;
	} cases[] = {
		{ TDLib::State::Waiting, 1700000000, 0, "waiting" },
		{ TDLib::State::Ready, 1700000100, 0, "ready" },
		{ TDLib::State::Ready, 1700000123, 7000000001, "ready" },
		{ TDLib::State::Closing, 1700000456, 7000000001, "closing" },
	};
	for (const Case &c : cases) {
		{
			std::lock_guard<std::mutex> lk(mtx);
			cur = { c.state, c.since, c.user_id };
			pub.cloned = (uint64_t)c.since + 1;
			pub.copied = (uint64_t)c.since + 2;
			pub.skipped = (uint64_t)c.since + 3;
			pub.replaced = (uint64_t)c.since + 4;
			pub.failed = (uint64_t)c.since + 5;
			dbs.retries = (uint64_t)c.since + 6;
			dbs.given_up = (uint64_t)c.since + 7;
			dbs.failing_since = c.since + 8;
			dbs.serial_queue = (size_t)c.since + 9;
		}
		printf("GET /v1/status while %s\n", c.name);
		r = get(port, "/v1/status", bearer);
		CHECK(r.status == 200, "answers 200");
		nlohmann::json j = nlohmann::json::parse(r.body, nullptr, false);
		CHECK(j.is_object() && j.size() == 5, "an object of five fields");
		CHECK(j.is_object() && j.value("tdlib", "") == c.name,
		      "tdlib names the state");
		CHECK(j.is_object() && j.contains("since") &&
		      j["since"].is_number_integer() &&
		      j["since"].get<int64_t>() == c.since,
		      "since is the change time");
		if (c.user_id == 0) {
			CHECK(j.is_object() && j.contains("account") &&
			      j["account"].is_null(),
			      "account is null before getMe answers");
		} else {
			CHECK(j.is_object() && j.contains("account") &&
			      j["account"].is_object() &&
			      j["account"].size() == 1 &&
			      j["account"].value("user_id", (int64_t)0) ==
				      c.user_id,
			      "account.user_id is the account's id");
		}
		const uint64_t b = (uint64_t)c.since;
		CHECK(j.is_object() && j.contains("store") &&
		      j["store"].is_object() && j["store"].size() == 5 &&
		      j["store"].value("cloned", (uint64_t)0) == b + 1 &&
		      j["store"].value("copied", (uint64_t)0) == b + 2 &&
		      j["store"].value("skipped", (uint64_t)0) == b + 3 &&
		      j["store"].value("replaced", (uint64_t)0) == b + 4 &&
		      j["store"].value("failed", (uint64_t)0) == b + 5,
		      "store has the five publish counters");
		CHECK(j.is_object() && j.contains("db") &&
		      j["db"].is_object() && j["db"].size() == 4 &&
		      j["db"].value("retries", (uint64_t)0) == b + 6 &&
		      j["db"].value("given_up", (uint64_t)0) == b + 7 &&
		      j["db"].value("failing_since", (int64_t)0) ==
			      c.since + 8 &&
		      j["db"].value("serial_queue", (uint64_t)0) == b + 9,
		      "db has the retry counters and the queue depth");
	}

	printf("GET /v1/status while every handler thread is busy\n");
	{
		std::vector<std::thread> slow;
		for (int i = 0; i < 3; i++)
			slow.emplace_back([&] { get(port, "/v1/slow", bearer); });
		{
			std::unique_lock<std::mutex> lk(slow_mtx);
			slow_cv.wait_for(lk, std::chrono::seconds(10),
					 [&] { return slow_entered > 0; });
		}
		auto st = std::async(std::launch::async, [&] {
			return get(port, "/v1/status", bearer);
		});
		const bool quick = st.wait_for(std::chrono::seconds(2)) ==
				   std::future_status::ready;
		{
			std::lock_guard<std::mutex> lk(slow_mtx);
			slow_release = true;
		}
		slow_cv.notify_all();
		Reply sr = st.get();
		for (auto &t : slow)
			t.join();
		CHECK(quick && sr.status == 200,
		      "answers at once, not behind the slow requests");
	}

	api.stop();

	if (g_failures) {
		printf("%d check(s) failed\n", g_failures);
		return 1;
	}
	printf("all checks passed\n");
	return 0;
}
