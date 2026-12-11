-- Give back the empty first-sight phone rows.
--
-- A user had one when they have no phone row at all, or when their
-- earliest phone row was written more than a second after the user (a
-- first-sight row is written with the user). It comes back under a new
-- id, dated at the user's creation; 000053's down migration orders the
-- phone rows by created_at for that reason. Users first seen after the
-- up migration with an empty phone get one too, as the old rule wrote.
-- One statement, rolled back whole after a failure.
--
-- Not exact for a user whose empty first row was written more than a
-- second after the user: the up migration kept that row, and this adds
-- another. On a production-sized copy, up and down for 000053 and
-- 000054 gave back every title and name row exactly, and all but 4 of
-- 600,151 phone rows, with 3 rows more, all for 7 such users.

INSERT INTO telegram_user_hist_phone_num (user_id, phone_number, created_at)
SELECT u.id, '', u.created_at
FROM telegram_users u
LEFT JOIN (
	SELECT user_id, MIN(created_at) AS first_at
	FROM telegram_user_hist_phone_num
	GROUP BY user_id
) p ON p.user_id = u.id
WHERE p.user_id IS NULL
   OR p.first_at > u.created_at + INTERVAL 1 SECOND;
