// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Copyright (C) 2026 Alviro Iskandar Setiawan <alviro.iskandar@gnuweeb.org>
 */
/*
 * group_user_upsert_db_test -- what DB::upsertGroup and DB::upsertUser
 * write when nothing, or only part, of what they are given is new. Against
 * a MySQL with every migration applied. It writes rows under ids no real
 * chat or user has and deletes them after; run it only against a
 * throwaway database:
 *
 *   TGL_TEST_MYSQL_HOST=127.0.0.1 TGL_TEST_MYSQL_PORT=3306
 *   TGL_TEST_MYSQL_USER=root TGL_TEST_MYSQL_PASSWORD=...
 *   TGL_TEST_MYSQL_DB=tgloggerd build/group_user_upsert_db_test
 *
 * Without TGL_TEST_MYSQL_HOST it does nothing and exits 77 (skipped).
 */
#include <tgloggerd/DB.hpp>

#include <cstdio>
#include <cstdlib>
#include <cctype>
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

/* Ids no real chat or user has. */
static const int64_t kGroup = -4242031;
static const int64_t kGroup2 = -4242032;
static const int64_t kUser = 4231, kUser2 = 4232, kUser3 = 4233;
/* Usernames no real account holds (Telegram's are at least 4 chars of
 * [A-Za-z0-9_]; these are 31-32 and start with a digit). */
static const char *kName = "9upsertTestCaseName_user000001";
static const char *kGName = "9upsertTestCaseName_group00001";

static std::string env(const char *k, const char *def = "")
{
	const char *v = std::getenv(k);
	return v ? v : def;
}

static void cleanup(mysql::Database &raw)
{
	/* Admins first: they reference both the group and the user. */
	for (int64_t g : { kGroup, kGroup2 }) {
		raw.execute("DELETE FROM telegram_group_admin_hist"
			    " WHERE group_id = ?", { g });
		raw.execute("DELETE FROM telegram_group_admins"
			    " WHERE group_id = ?", { g });
	}
	for (int64_t u : { kUser, kUser2, kUser3 }) {
		raw.execute("DELETE FROM telegram_user_extra_info"
			    " WHERE user_id = ?", { u });
		raw.execute("DELETE FROM telegram_user_hist_bio"
			    " WHERE user_id = ?", { u });
		raw.execute("DELETE FROM telegram_user_hist_usernames_events"
			    " WHERE user_id = ?", { u });
		raw.execute("DELETE FROM telegram_user_usernames"
			    " WHERE user_id = ?", { u });
		raw.execute("DELETE FROM telegram_users WHERE id = ?", { u });
	}
	raw.execute("DELETE FROM telegram_user_usernames WHERE username = ?",
		    { std::string(kName) });
	raw.execute("DELETE FROM telegram_user_usernames WHERE username"
		    " LIKE '9upsertTest%'");
	raw.execute("DELETE FROM telegram_group_hist_usernames_events"
		    " WHERE group_id = ?", { kGroup });
	raw.execute("DELETE FROM telegram_group_usernames WHERE username = ?",
		    { std::string(kGName) });
	for (int64_t g : { kGroup, kGroup2 }) {
		raw.execute("DELETE FROM telegram_group_hist_description"
			    " WHERE group_id = ?", { g });
		raw.execute("DELETE FROM telegram_group_hist_title"
			    " WHERE group_id = ?", { g });
		raw.execute("DELETE FROM `telegram_groups` WHERE id = ?", { g });
	}
}

static models::Group group(int64_t id, const std::string &desc, bool known)
{
	models::Group g;
	g.id = id;
	g.type = models::GroupType::Supergroup;
	g.title = "upsert test";
	g.description = desc;
	g.description_known = known;
	return g;
}

static std::string one(mysql::Database &raw, const std::string &sql,
		       int64_t id)
{
	auto r = raw.query(sql, { id });
	return r.empty() ? "(none)" : r[0][0].value_or("NULL");
}

static void descriptions(DB &db, mysql::Database &raw)
{
	printf("a group's description:\n");
	const std::string desc_sql =
		"SELECT description FROM `telegram_groups` WHERE id = ?";
	const std::string upd_sql =
		"SELECT updated_at FROM `telegram_groups` WHERE id = ?";
	const std::string hist_sql =
		"SELECT COUNT(*) FROM telegram_group_hist_description"
		" WHERE group_id = ?";

	db.upsertGroup(group(kGroup, "About us", true));
	CHECK(one(raw, desc_sql, kGroup) == "About us",
	      "a known description is stored");
	raw.execute("UPDATE `telegram_groups` SET updated_at ="
		    " '2026-01-01 00:00:00' WHERE id = ?", { kGroup });
	const std::string hist = one(raw, hist_sql, kGroup);

	db.upsertGroup(group(kGroup, "", false));
	CHECK(one(raw, desc_sql, kGroup) == "About us",
	      "one not known yet (no full info) keeps the stored text");
	CHECK(one(raw, upd_sql, kGroup) == "2026-01-01 00:00:00",
	      "and changes nothing in the row");
	CHECK(one(raw, hist_sql, kGroup) == hist, "nor in the history");

	db.upsertGroup(group(kGroup, "", true));
	CHECK(one(raw, desc_sql, kGroup).empty(),
	      "a known empty description clears it");

	db.upsertGroup(group(kGroup2, "", false));
	CHECK(one(raw, desc_sql, kGroup2).empty(),
	      "a new group with none known yet gets ''");
}

static std::string lower(std::string s)
{
	for (auto &c : s)
		c = (char)std::tolower((unsigned char)c);
	return s;
}

static models::User user(int64_t id, const std::string &uname)
{
	models::User u;
	u.id = id;
	u.first_name = "upsert test";
	u.active_usernames = { uname };
	return u;
}

static void usernames(DB &db, mysql::Database &raw)
{
	printf("a user's username changing only its capitalisation:\n");
	const std::string ev =
		"SELECT COUNT(*) FROM telegram_user_hist_usernames_events"
		" WHERE user_id = ?";
	const std::string stored =
		"SELECT username FROM telegram_user_usernames WHERE user_id = ?";
	const std::string low = lower(kName);
	db.upsertUser(user(kUser, kName));
	const int first = std::stoi(one(raw, ev, kUser));
	for (int i = 0; i < 3; i++)
		db.upsertUser(user(kUser, low));
	CHECK(std::stoi(one(raw, ev, kUser)) - first == 2,
	      "one removed/added pair, not one per sync");
	CHECK(one(raw, stored, kUser) == low, "the row takes the new spelling");

	printf("a username moving to another user with other capitals:\n");
	db.upsertUser(user(kUser, "9upsertTestOther_user000000001"));
	db.upsertUser(user(kUser2, kName));
	const int moved = std::stoi(one(raw, ev, kUser2));
	db.upsertUser(user(kUser2, kName));
	db.upsertUser(user(kUser2, kName));
	CHECK(std::stoi(one(raw, ev, kUser2)) == moved,
	      "its new owner's syncs log nothing more");
	CHECK(one(raw, stored, kUser2) == kName,
	      "and the row has the new owner's spelling");

	printf("a group's username changing only its capitalisation:\n");
	const std::string gev =
		"SELECT COUNT(*) FROM telegram_group_hist_usernames_events"
		" WHERE group_id = ?";
	const std::string gstored =
		"SELECT username FROM telegram_group_usernames WHERE group_id = ?";
	models::Group g = group(kGroup, "", false);
	g.active_usernames = { kGName };
	db.upsertGroup(g);
	const int gfirst = std::stoi(one(raw, gev, kGroup));
	g.active_usernames = { lower(kGName) };
	for (int i = 0; i < 3; i++)
		db.upsertGroup(g);
	CHECK(std::stoi(one(raw, gev, kGroup)) - gfirst == 2,
	      "one removed/added pair, not one per sync");
	CHECK(one(raw, gstored, kGroup) == lower(kGName),
	      "the row takes the new spelling");
}

/* Write operations on @table so far: inserts (attempts included, as an
 * upsert hitting a duplicate key counts), updates and deletes. */
static long long writes(mysql::Database &raw, const char *table)
{
	auto r = raw.query("SELECT COUNT_WRITE"
			   " FROM performance_schema.table_io_waits_summary_by_table"
			   " WHERE OBJECT_SCHEMA = DATABASE() AND OBJECT_NAME = ?",
			   { std::string(table) });
	return r.empty() ? -1 : std::stoll(r[0][0].value_or("-1"));
}

static void unchanged_syncs(DB &db, mysql::Database &raw)
{
	printf("an unchanged resync of usernames and admins:\n");
	models::User u = user(kUser, "9upsertTestSteady_user00000001");
	u.disabled_usernames = { "9upsertTestSteady_user00000002" };
	db.upsertUser(u);
	long long w = writes(raw, "telegram_user_usernames");
	db.upsertUser(u);
	db.upsertUser(u);
	CHECK(writes(raw, "telegram_user_usernames") == w,
	      "a user's usernames are not written again");
	std::swap(u.active_usernames, u.disabled_usernames);
	db.upsertUser(u);
	CHECK(writes(raw, "telegram_user_usernames") > w,
	      "but are when their kinds change");

	models::Group g = group(kGroup, "", false);
	g.active_usernames = { "9upsertTestSteady_group0000001" };
	db.upsertGroup(g);
	w = writes(raw, "telegram_group_usernames");
	db.upsertGroup(g);
	CHECK(writes(raw, "telegram_group_usernames") == w,
	      "nor a group's");
	raw.execute("DELETE FROM telegram_group_usernames WHERE username = ?",
		    { std::string("9upsertTestSteady_group0000001") });

	models::GroupAdminList al;
	al.group_id = kGroup;
	models::GroupAdmin a;
	a.user_id = kUser;
	a.can_pin_messages = true;
	a.joined_date = 1700000000;
	al.admins = { a };
	db.syncGroupAdmins(al);
	const std::string hist = one(raw, "SELECT COUNT(*) FROM"
				     " telegram_group_admin_hist WHERE group_id = ?",
				     kGroup);
	w = writes(raw, "telegram_group_admins");
	db.syncGroupAdmins(al);
	db.syncGroupAdmins(al);
	CHECK(writes(raw, "telegram_group_admins") == w,
	      "an unchanged admin is not written again");
	al.admins[0].joined_date = 1700000099;
	db.syncGroupAdmins(al);
	CHECK(one(raw, "SELECT joined_date FROM telegram_group_admins"
		       " WHERE group_id = ?", kGroup) == "1700000099",
	      "a new join date alone is still written");
	CHECK(one(raw, "SELECT COUNT(*) FROM telegram_group_admin_hist"
		       " WHERE group_id = ?", kGroup) == hist,
	      "without a history row, as before");
}

/* Birthday UPDATE statements run so far. Such an UPDATE with the stored
 * values writes no row, so it is counted as a statement, not a write. */
static long long birthday_updates(mysql::Database &raw)
{
	auto r = raw.query("SELECT COALESCE(SUM(COUNT_STAR), 0)"
			   " FROM performance_schema.events_statements_summary_by_digest"
			   " WHERE DIGEST_TEXT LIKE"
			   " 'EXECUTE UPDATE `telegram_users` SET `birthday_day`%'");
	return r.empty() ? -1 : std::stoll(r[0][0].value_or("-1"));
}

static void users_unchanged(DB &db, mysql::Database &raw)
{
	printf("an unchanged user and birthday:\n");
	models::User u = user(kUser2, "9upsertTestSame_user000000001");
	u.last_name = "same";
	u.is_contact = true;		/* the name is stored as contact name */
	u.accent_color_id = 3;
	u.is_premium = true;
	db.upsertUser(u);
	long long w = writes(raw, "telegram_users");
	db.upsertUser(u);
	db.upsertUser(u);
	CHECK(writes(raw, "telegram_users") == w,
	      "an unchanged user is not written again");
	u.is_verified = true;
	db.upsertUser(u);
	CHECK(writes(raw, "telegram_users") > w &&
	      one(raw, "SELECT is_verified FROM telegram_users"
		       " WHERE id = ?", kUser2) == "1",
	      "a changed flag alone is still written");
	u.is_contact = false;
	db.upsertUser(u);
	CHECK(one(raw, "SELECT COUNT(*) FROM telegram_users WHERE id = ?"
		       " AND contact_first_name IS NULL AND is_contact = 0",
		  kUser2) == "1",
	      "and so is a contact name that went away");

	models::UserFullInfo fi;
	fi.user_id = kUser2;
	fi.birthday_day = 29;
	fi.birthday_month = 2;
	db.upsertUserFullInfo(fi);
	w = birthday_updates(raw);
	db.upsertUserFullInfo(fi);
	db.upsertUserFullInfo(fi);
	CHECK(w > 0 && birthday_updates(raw) == w,
	      "an unchanged birthday is not written again");
	fi.birthday_year = 2000;
	db.upsertUserFullInfo(fi);
	CHECK(one(raw, "SELECT CONCAT_WS('-', birthday_year, birthday_month,"
		       " birthday_day) FROM telegram_users WHERE id = ?",
		  kUser2) == "2000-2-29",
	      "a birthday that gained its year is written");
	fi.birthday_day.reset();
	fi.birthday_month.reset();
	fi.birthday_year.reset();
	db.upsertUserFullInfo(fi);
	CHECK(one(raw, "SELECT COUNT(*) FROM telegram_users WHERE id = ?"
		       " AND birthday_day IS NULL AND birthday_year IS NULL",
		  kUser2) == "1",
	      "and one that went away is cleared");
}

/* Rows inserted plus deleted in telegram_user_extra_info so far. */
static long long extra_writes(mysql::Database &raw)
{
	auto r = raw.query("SELECT COUNT_INSERT + COUNT_DELETE"
			   " FROM performance_schema.table_io_waits_summary_by_table"
			   " WHERE OBJECT_SCHEMA = DATABASE()"
			   " AND OBJECT_NAME = 'telegram_user_extra_info'");
	return r.empty() ? -1 : std::stoll(r[0][0].value_or("-1"));
}

static void extra_info(DB &db, mysql::Database &raw)
{
	printf("a user whose extra info is all default:\n");
	const std::string has_row =
		"SELECT COUNT(*) FROM telegram_user_extra_info WHERE user_id = ?";
	models::User u;
	u.id = kUser3;
	u.first_name = "extra test";
	long long w = extra_writes(raw);
	db.upsertUser(u);
	db.upsertUser(u);
	CHECK(extra_writes(raw) == w && one(raw, has_row, kUser3) == "0",
	      "the user object writes no extra info row");
	models::UserFullInfo fi;
	fi.user_id = kUser3;
	fi.personal_chat_id = -4242099;		/* a channel not stored */
	w = extra_writes(raw);
	db.upsertUserFullInfo(fi);
	CHECK(extra_writes(raw) == w && one(raw, has_row, kUser3) == "0",
	      "nor does a full info without bio or stored personal chat");

	printf("one value set, then back to its default:\n");
	u.language_code = "en";
	db.upsertUser(u);
	CHECK(one(raw, has_row, kUser3) == "1", "the row is created");
	u.language_code.clear();
	db.upsertUser(u);
	CHECK(one(raw, has_row, kUser3) == "0", "and removed again");

	printf("a bio, with the user object's values at default:\n");
	fi.bio = "\xc2\xad\xc2\xad";		/* two soft hyphens */
	db.upsertUserFullInfo(fi);
	db.upsertUser(u);
	CHECK(one(raw, has_row, kUser3) == "1",
	      "a bio of zero-weight characters keeps the row");
	fi.bio = "about me";
	db.upsertUserFullInfo(fi);
	db.upsertUser(u);
	CHECK(one(raw, "SELECT bio FROM telegram_user_extra_info"
		       " WHERE user_id = ?", kUser3) == "about me",
	      "a bio keeps the row when the user object comes again");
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
	cfg.pool_size = 2;
	DB db(cfg);
	mysql::Database raw(cfg);
	cleanup(raw);

	descriptions(db, raw);
	usernames(db, raw);
	extra_info(db, raw);
	unchanged_syncs(db, raw);
	users_unchanged(db, raw);

	cleanup(raw);
	if (g_failures) {
		printf("%d check(s) failed\n", g_failures);
		return 1;
	}
	printf("all checks passed\n");
	return 0;
}
