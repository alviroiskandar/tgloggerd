-- SPDX-License-Identifier: GPL-2.0-or-later
--
-- The Telegram -> Discord forwarder's queued work, kept across a restart of
-- the daemon: posts, edits and "(Deleted)" tombstones that wait, mostly for a
-- webhook's rate limit. A row exists only while its job is unfinished, and
-- only for a job that had to wait at all, so the table is normally empty.
--
-- The daemon alone uses it. Within one endpoint, id order is the order in
-- which the jobs are sent.
CREATE TABLE telegram_discord_queue (
	id                  BIGINT UNSIGNED NOT NULL AUTO_INCREMENT,

	endpoint_id         BIGINT UNSIGNED NOT NULL
	                                    COMMENT 'FK to discord_endpoints.id: the webhook the job sends to.',
	op                  ENUM('text', 'media', 'edit', 'delete') NOT NULL
	                                    COMMENT 'What the job sends: a message''s text or media, an edit, a tombstone.',
	telegram_chat_id    BIGINT          NOT NULL
	                                    COMMENT 'Telegram chat_id of the source message.',
	telegram_message_id BIGINT          NOT NULL
	                                    COMMENT 'Telegram server message id of the source message.',
	preview_done        TINYINT(1)      NOT NULL DEFAULT 0
	                                    COMMENT '1 once the reply preview is sent and the post itself is not.',
	payload             JSON            NOT NULL
	                                    COMMENT 'What the job needs and the message row lacks (text with formatting, sender, reply, flags).',

	created_at          DATETIME        NOT NULL DEFAULT CURRENT_TIMESTAMP,

	PRIMARY KEY (id),
	KEY idx_tdq_endpoint (endpoint_id),
	CONSTRAINT fk_tdq_endpoint FOREIGN KEY (endpoint_id)
		REFERENCES discord_endpoints (id)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_0900_ai_ci
  COMMENT='Unfinished Telegram -> Discord forwarding jobs, resumed at the daemon''s start.';
