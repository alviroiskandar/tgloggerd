// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Copyright (C) 2026 Alviro Iskandar Setiawan <alviro.iskandar@gnuweeb.org>
 */
#include "StatusApi.hpp"

namespace tgloggerd {

void registerStatusApi(InternalApi &api,
		       std::function<TDLib::Status()> status,
		       std::function<blob::Counters()> store,
		       std::function<DbStatus()> db)
{
	/*
	 * On the I/O thread: the web and the monitor ask for the status to
	 * tell whether the daemon is there at all, which must not wait
	 * behind handler threads busy with slow requests. Everything below
	 * is a counter or a short lock.
	 */
	api.inlineRoute("GET", "/v1/status",
		  [status = std::move(status), store = std::move(store),
		   db = std::move(db)](const InternalApi::Request &) {
		TDLib::Status st = status();
		const blob::Counters pub = store();
		const DbStatus d = db();

		InternalApi::Response r;
		r.body = {
			{ "tdlib", TDLib::stateName(st.state) },
			{ "since", st.since },
			{ "account", nullptr },
			{ "store", {
				{ "cloned", pub.cloned },
				{ "copied", pub.copied },
				{ "skipped", pub.skipped },
				{ "replaced", pub.replaced },
				{ "failed", pub.failed },
			} },
			{ "db", {
				{ "retries", d.retries },
				{ "given_up", d.given_up },
				{ "failing_since", d.failing_since },
				{ "serial_queue", d.serial_queue },
			} },
		};
		if (st.account_user_id != 0)
			r.body["account"] = { { "user_id", st.account_user_id } };
		return r;
	});
}

} /* namespace tgloggerd */
