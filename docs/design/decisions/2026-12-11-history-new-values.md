# Decision log: 2026-12-11, A name, title or phone history row holds the new value

Decided on 2026-12-11, after the database review's finding on the
history tables:

- A row of `telegram_user_hist_name`, `telegram_group_hist_title` or
  `telegram_user_hist_phone_num` holds the value from its time on: the
  value seen first, then at each change the value it changed to. The
  newest row is the current value.
- Until now each change stored the value being replaced. Every reader
  (the web's timeline, the MCP history tools, the "(ever)" search
  fields) reads a row as "changed to <value> at <time>", so every change
  after the first showed the previous value as the new one, the first
  value showed twice, and the current value was in no row. Bio,
  description and photo history already record the new value
  ([2026-11-19-photo-history-rows](2026-11-19-photo-history-rows.md));
  these three now follow the same rule.
- The rows written before are converted once (migration 000053): row 1
  keeps its value, row k >= 2 takes row k+1's, and the last row takes
  the current value. This rewrites existing data, which the migrations
  otherwise do not, and was decided as such; its down migration is the
  documented inverse.
- A user's first phone row is written only when a number is known
  (most users' number is hidden from the account); the empty first-sight
  rows written before are removed (migration 000054). An empty phone in
  a later row means the number became hidden.
- Readers label a user's or group's first row "first seen" rather than
  a change, and an empty phone "hidden" rather than "cleared".
- Clears of a bio or a description are still not recorded.
