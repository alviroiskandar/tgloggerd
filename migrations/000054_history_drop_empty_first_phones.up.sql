-- Remove the empty first-sight phone rows.
--
-- The phone history started every user with the phone seen first, which
-- for most users is empty: the account sees the number only of contacts
-- and of users who share it. Such a row reads as a number cleared, and
-- the daemon no longer writes it (a user's first row is now the first
-- number seen). A later row with an empty phone stays: it means the
-- number became hidden.
--
-- A row goes only if it is the user's first AND was written with the user
-- (within a second of telegram_users.created_at), so a change row that
-- became a user's first through this deletion is never taken. One
-- statement: after a failure it is rolled back whole, and "force 53, up"
-- runs it again. Runs after 000053, which moved each change row's value.
-- On a production-sized copy it removed 586,976 of 600,151 rows in about
-- 10 s (14 MB of row-based binary log); a second run removes nothing.

DELETE h FROM telegram_user_hist_phone_num h
JOIN (
	SELECT MIN(id) AS id
	FROM telegram_user_hist_phone_num
	GROUP BY user_id
) f ON f.id = h.id
JOIN telegram_users u ON u.id = h.user_id
WHERE LENGTH(h.phone_number) = 0
  AND h.created_at <= u.created_at + INTERVAL 1 SECOND;
