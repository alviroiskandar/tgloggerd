-- Name, title and phone history rows hold the value from their time on.
--
-- Until now telegram_user_hist_name, telegram_group_hist_title and
-- telegram_user_hist_phone_num stored the value seen first, then, at each
-- change, the value being REPLACED. Every reader (the web's timeline, the
-- MCP history tools, the "(ever)" search fields) reads a row as "changed
-- to <value> at <time>", so every change after the first showed the
-- previous value as the new one, the first value showed twice, and the
-- current value appeared nowhere. The daemon now records the new value,
-- as the bio, description and photo history already do; this converts
-- the rows written before.
--
-- Per owner, ordered by id, row 1 keeps its first-sight value. Row k >= 2
-- recorded the value before change k, which is row k+1's value under the
-- old rule, so it takes row k+1's value, and the last row takes the
-- current value (telegram_users, telegram_groups, and the phone in
-- telegram_user_extra_info, which has no row when the phone is empty).
--
-- 000054 then removes the empty first-sight phone rows, which the daemon
-- no longer writes.
--
-- These statements must land together, and none may run twice (a second
-- shift would shift again), so they are one transaction: after a failure
-- nothing of it is in, and "force 52, up" runs it again.
--
-- Rows changed: at most the rows after each owner's first. No table
-- changes.

START TRANSACTION;

UPDATE telegram_user_hist_name h
JOIN (
	SELECT id,
	       ROW_NUMBER() OVER w AS rn,
	       LEAD(id) OVER w AS next_id,
	       LEAD(first_name) OVER w AS next_first,
	       LEAD(last_name) OVER w AS next_last
	FROM telegram_user_hist_name
	WINDOW w AS (PARTITION BY user_id ORDER BY id)
) x ON x.id = h.id
JOIN telegram_users u ON u.id = h.user_id
SET h.first_name = IF(x.next_id IS NULL, u.first_name, x.next_first),
    h.last_name = IF(x.next_id IS NULL, u.last_name, x.next_last)
WHERE x.rn >= 2;

UPDATE telegram_group_hist_title h
JOIN (
	SELECT id,
	       ROW_NUMBER() OVER w AS rn,
	       LEAD(id) OVER w AS next_id,
	       LEAD(title) OVER w AS next_title
	FROM telegram_group_hist_title
	WINDOW w AS (PARTITION BY group_id ORDER BY id)
) x ON x.id = h.id
JOIN telegram_groups g ON g.id = h.group_id
SET h.title = IF(x.next_id IS NULL, g.title, x.next_title)
WHERE x.rn >= 2;

-- LEFT JOIN: a user whose phone is empty has no extra info row at all.
UPDATE telegram_user_hist_phone_num h
JOIN (
	SELECT id,
	       ROW_NUMBER() OVER w AS rn,
	       LEAD(id) OVER w AS next_id,
	       LEAD(phone_number) OVER w AS next_phone
	FROM telegram_user_hist_phone_num
	WINDOW w AS (PARTITION BY user_id ORDER BY id)
) x ON x.id = h.id
LEFT JOIN telegram_user_extra_info e ON e.user_id = h.user_id
SET h.phone_number = IF(x.next_id IS NULL,
			COALESCE(e.phone_number, ''), x.next_phone)
WHERE x.rn >= 2;

COMMIT;
