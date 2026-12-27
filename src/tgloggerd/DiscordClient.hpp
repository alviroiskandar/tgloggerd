// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Copyright (C) 2026 Alviro Iskandar Setiawan <alviro.iskandar@gnuweeb.org>
 */
#ifndef TGLOGGERD__DISCORD_CLIENT_HPP
#define TGLOGGERD__DISCORD_CLIENT_HPP

#include <string>

namespace tgloggerd {

struct DiscordResponse {
	long		status = 0;  /* HTTP status; 0 = transport error. */
	std::string	body;        /* response body (may hold a Discord error). */
	std::string	error;       /* transport error message when status == 0. */
	std::string	message_id;  /* created Discord message id (POST ?wait). */
	double		retry_after = 0.0; /* on a 429: seconds; 0 = not given. */
	bool		global = false;    /* on a 429: it covers every webhook. */

	bool ok(void) const { return status >= 200 && status < 300; }
	bool limited(void) const { return status == 429; }
};

/* Escape `s` so it can be embedded inside a JSON string literal. */
std::string json_escape(const std::string &s);

/*
 * A minimal Discord webhook HTTP client over libcurl. Thread-safe: every call
 * uses its own easy handle, so it may be invoked concurrently from several
 * threads. Call global_init() once at startup (curl_global_init is not
 * thread-safe) before any concurrent use.
 *
 * Every call makes one request. On HTTP 429 nothing was done, and trying again
 * after DiscordResponse::retry_after is up to the caller (WebhookLanes).
 */
class DiscordClient {
public:
	/* Initialize libcurl globally. Call once at startup, single-threaded. */
	static void global_init(void);

	/*
	 * POST `json_body` (Content-Type: application/json) to the webhook `url`.
	 * Uses ?wait=true so the created message id comes back in
	 * DiscordResponse::message_id.
	 */
	DiscordResponse post_json(const std::string &url,
				  const std::string &json_body);

	/*
	 * Edit a previously-sent webhook message:
	 * PATCH <webhook_url>/messages/<message_id> with `json_body`.
	 */
	DiscordResponse patch_json(const std::string &webhook_url,
				   const std::string &message_id,
				   const std::string &json_body);

	/*
	 * GET the webhook object (its JSON carries guild_id/channel_id, needed to
	 * build a message jump link). No body is sent.
	 */
	DiscordResponse get(const std::string &url);

private:
	DiscordResponse request(const char *method, const std::string &url,
				const std::string &json_body);
};

} /* namespace tgloggerd */

#endif /* #ifndef TGLOGGERD__DISCORD_CLIENT_HPP */
