<!-- SPDX-License-Identifier: GPL-2.0-or-later -->

# Decision log: 2026-12-28, staying signed in

For the option on the login page to stay signed in for 30 days.
Personal devices were signed out after `WEB_SESSION_TIMEOUT`, which is
short because it also covers shared ones.

- **Chosen at each sign-in, off by default.** `POST /api/login` takes an
  optional `remember`. A client that does not send it gets the session
  it got before.
- **30 days from the sign-in, not extended by use.** The end is then
  known when the cookie is issued, and the cookie format stays as it is
  (2026-11-18-sessions-list.md). The length is a constant, since the
  login page names it.
- **It never shortens a session.** With a longer `WEB_SESSION_TIMEOUT`,
  or none, `remember` changes nothing.
- **A reissued cookie does not end before the one it replaces.** A
  password change and "sign out all others" give the acting session a
  new cookie, which would otherwise fall back to the short lifetime. It
  gets at most 30 days from then, so an expiry from a time when sessions
  never ended is not carried over.
- **Ending one early works as for any session**: signing out, ending it
  from the sessions page, a password change on another device, or
  disabling the account. Until then, whoever holds the device or a copy
  of the cookie is signed in, for up to 30 days.
