// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Copyright (C) 2026 Alviro Iskandar Setiawan <alviro.iskandar@gnuweeb.org>
 */
/*
 * contact_name_test -- which name columns and name history rows a user
 * report gives (models::planUserName). A history row holds the name from
 * its time on: a first sight and every change record the new own name,
 * a contact's name (the account's label) none.
 */
#include <tgloggerd/models/ContactName.hpp>

#include <cstdio>
#include <optional>
#include <vector>

using namespace tgloggerd::models;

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

static const Name kAnn{ "Ann", "Lee" }, kAnnie{ "Annie", "Smith" },
	kLabel{ "Ann", "(work)" };

static ReportedUserName report(const Name &n, bool contact)
{
	ReportedUserName r;
	r.name = n;
	r.is_contact = contact;
	return r;
}

static StoredUserName stored(const Name &n, bool known,
			     std::optional<bool> contact = false)
{
	StoredUserName s;
	s.name = n;
	s.own_name_known = known;
	s.is_contact = contact;
	return s;
}

int main(void)
{
	printf("a user seen for the first time:\n");
	{
		auto p = planUserName(nullptr, report(kAnn, false), std::nullopt);
		CHECK(p.name == kAnn && p.own_name_known &&
		      p.hist == std::vector<Name>{ kAnn } && !p.contact_name,
		      "their own name, recorded as the first row");
		p = planUserName(nullptr, report(kLabel, true), std::nullopt);
		CHECK(p.hist.empty() && !p.own_name_known &&
		      p.contact_name == kLabel,
		      "a contact: the account's label, and no history row");
	}

	printf("a user's own name again:\n");
	{
		StoredUserName s = stored(kAnn, true);
		auto p = planUserName(&s, report(kAnn, false), std::nullopt);
		CHECK(p.hist.empty(), "unchanged: no row");
		p = planUserName(&s, report(kAnnie, false), std::nullopt);
		CHECK(p.name == kAnnie && p.hist == std::vector<Name>{ kAnnie },
		      "changed: the row holds the NEW name");
		StoredUserName u = stored(kLabel, false, true);
		p = planUserName(&u, report(kAnn, false), std::nullopt);
		CHECK(p.name == kAnn && p.own_name_known &&
		      p.hist == std::vector<Name>{ kAnn },
		      "an own name first seen after being a contact is the"
		      " first row");
	}

	printf("a contact's report:\n");
	{
		StoredUserName s = stored(kAnn, true, true);
		auto p = planUserName(&s, report(kLabel, true), std::nullopt);
		CHECK(p.name == kAnn && p.own_name_known && p.hist.empty() &&
		      p.contact_name == kLabel,
		      "the own name stays; the label is not history");
		StoredUserName old = stored(kLabel, true, std::nullopt);
		p = planUserName(&old, report(kLabel, true), Name(kAnnie));
		CHECK(p.name == kAnnie && p.own_name_known && p.hist.empty(),
		      "stored before the split: the own name comes from"
		      " history, adding no row");
		p = planUserName(&old, report(kLabel, true), std::nullopt);
		CHECK(!p.own_name_known && p.hist.empty(),
		      "and without one, no own name is known");
	}

	if (g_failures) {
		printf("%d check(s) failed\n", g_failures);
		return 1;
	}
	printf("all checks passed\n");
	return 0;
}
