-- Restore "a history row holds the value being replaced".
--
-- The inverse of the up migration. Under the old rule row 1 held the
-- first value and row k >= 2 the value before change k, which is what
-- row k-1 holds under the new one: so row k >= 2 takes row k-1's value,
-- and the current value, which the old rule kept out of the history,
-- drops out again.
--
-- The phone rows order by created_at, then id: 000054's down migration
-- gives back the empty first-sight rows under new ids, dated at the
-- user's creation.
--
-- Not exact for a name row that the contact split wrote with the new
-- value (a contact's own name seen for the first time, at most one per
-- user, at rank 1 or 2): it comes back as the first value. Every other
-- row returns to what it held.
--
-- One transaction, as the up migration: none of it may run twice.

START TRANSACTION;

UPDATE telegram_user_hist_phone_num h
JOIN (
	SELECT id,
	       ROW_NUMBER() OVER w AS rn,
	       LAG(phone_number) OVER w AS prev_phone
	FROM telegram_user_hist_phone_num
	WINDOW w AS (PARTITION BY user_id ORDER BY created_at, id)
) x ON x.id = h.id
SET h.phone_number = x.prev_phone
WHERE x.rn >= 2;

UPDATE telegram_group_hist_title h
JOIN (
	SELECT id,
	       ROW_NUMBER() OVER w AS rn,
	       LAG(title) OVER w AS prev_title
	FROM telegram_group_hist_title
	WINDOW w AS (PARTITION BY group_id ORDER BY id)
) x ON x.id = h.id
SET h.title = x.prev_title
WHERE x.rn >= 2;

UPDATE telegram_user_hist_name h
JOIN (
	SELECT id,
	       ROW_NUMBER() OVER w AS rn,
	       LAG(first_name) OVER w AS prev_first,
	       LAG(last_name) OVER w AS prev_last
	FROM telegram_user_hist_name
	WINDOW w AS (PARTITION BY user_id ORDER BY id)
) x ON x.id = h.id
SET h.first_name = x.prev_first,
    h.last_name = x.prev_last
WHERE x.rn >= 2;

COMMIT;
