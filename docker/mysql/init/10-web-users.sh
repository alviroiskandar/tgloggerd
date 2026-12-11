#!/bin/bash
#
# MySQL first-initialization hook: create the web interface's own database and
# its two restricted users from the credentials in env/ (env/README).
#
# The official MySQL image runs every executable file in
# /docker-entrypoint-initdb.d exactly once -- only while the data directory is
# empty, and after it has created MYSQL_DATABASE / MYSQL_USER. On later starts
# the data directory already exists, so this does not run again and the
# accounts keep whatever they were first initialized with.
#
# Only grants that need no logger table are given here; the table-level ones
# follow the daemon's migrations (docker/mysql/web-grants.sql, run.sh),
# which the daemon applies as the logger's user (MYSQL_USER). So that user
# gets GRANT OPTION on its own database (where it already holds ALL), and
# the table in the web's database that records that step.
#
# TG_DB_CLIENT_HOST (env/settings.env, default '%') is the host the accounts
# accept logins from. The web's users are created with it, and when it is
# not '%', the image's own root@'%' and MYSQL_USER@'%' move to it, so a
# MySQL port reachable from outside offers none of them there.
set -euo pipefail

: "${MYSQL_ROOT_PASSWORD:?}" "${MYSQL_DATABASE:?}"
: "${WEB_DB_RO_USER:?}" "${WEB_DB_RO_PASSWORD:?}"
: "${WEB_DB_APP_USER:?}" "${WEB_DB_APP_PASSWORD:?}" "${WEB_DB_APP_NAME:?}"

# The values go into SQL as they are written in the env files, so each is
# quoted for where it goes: a string literal (user names, passwords) doubles
# its quotes and backslashes, a backquoted name (databases) doubles its
# backquotes. Unquoted, a password holding a quote or a backslash would
# break the statement or, worse, end the literal early.
lit() {
	local s=${1//\\/\\\\}
	printf "'%s'" "${s//\'/\'\'}"
}
ident() { printf '`%s`' "${1//\`/\`\`}"; }

# A database name in GRANT ... ON <db>.* is a LIKE pattern: '_' matches
# any one character and '%' any run, so granting on `tgloggerd_web`.*
# would also let the user create and drop a database such as
# `tgloggerd-web`. Escape the backslash, then the two wildcards, to grant
# on exactly the name given; CREATE DATABASE takes the literal name
# (ident).
grant_db() {
	local s=${1//\\/\\\\}
	s=${s//_/\\_}
	ident "${s//%/\\%}"
}

app_db=$(ident "$WEB_DB_APP_NAME")
app_grant_db=$(grant_db "$WEB_DB_APP_NAME")
logger_grant_db=$(grant_db "$MYSQL_DATABASE")
ro_user=$(lit "$WEB_DB_RO_USER")
ro_pass=$(lit "$WEB_DB_RO_PASSWORD")
app_user=$(lit "$WEB_DB_APP_USER")
app_pass=$(lit "$WEB_DB_APP_PASSWORD")
host=$(lit "${TG_DB_CLIENT_HOST:-%}")
# A prefix length (10.0.88.0/24) is refused: MySQL turns a client away at
# its host check when the only accounts for its address are written that
# way, so every account would be locked out. Netmasks
# (10.0.88.0/255.255.255.0) and patterns (10.0.88.%) work.
if [[ "${TG_DB_CLIENT_HOST:-%}" =~ /[0-9]+$ ]]; then
	echo "10-web-users.sh: TG_DB_CLIENT_HOST '${TG_DB_CLIENT_HOST}' uses a prefix length; write the netmask (e.g. 10.0.88.0/255.255.255.0)" >&2
	exit 1
fi

# The image's accounts, created with '%' before this hook runs. root keeps
# root@localhost, which this hook signs in with.
moves=
if [ "${TG_DB_CLIENT_HOST:-%}" != % ]; then
	for u in root "${MYSQL_USER:-}"; do
		[ -n "$u" ] || continue
		n=$(MYSQL_PWD="$MYSQL_ROOT_PASSWORD" mysql --protocol=socket -uroot -N \
			-e "SELECT COUNT(*) FROM mysql.user WHERE user = $(lit "$u") AND host = '%'")
		[ "$n" = 1 ] && moves+="RENAME USER $(lit "$u")@'%' TO $(lit "$u")@${host};"$'\n'
	done
fi

# The logger's user, after its move to TG_DB_CLIENT_HOST above. GRANT
# OPTION on the same database pattern the image granted ALL on, and not on
# *.*: it lets the daemon grant on its own tables and nothing else.
# web_grants_version is where run.sh records the grants step; a table-level
# grant that includes CREATE may name a table that does not exist yet.
logger_grants=
if [ -n "${MYSQL_USER:-}" ]; then
	logger_user=$(lit "$MYSQL_USER")
	logger_grants="GRANT GRANT OPTION ON ${logger_grant_db}.* TO ${logger_user}@${host};
GRANT ALL PRIVILEGES ON ${app_db}.web_grants_version TO ${logger_user}@${host};"
fi

# The root password reaches the client through its environment, not its
# command line, where any process in the container could read it.
MYSQL_PWD="$MYSQL_ROOT_PASSWORD" mysql --protocol=socket -uroot <<SQL
CREATE DATABASE IF NOT EXISTS ${app_db}
  CHARACTER SET utf8mb4 COLLATE utf8mb4_0900_ai_ci;

-- Read-only browsing over the logger's schema.
CREATE USER IF NOT EXISTS ${ro_user}@${host} IDENTIFIED BY ${ro_pass};
GRANT SELECT ON ${logger_grant_db}.* TO ${ro_user}@${host};

-- The table-level write grants on logger tables cannot be given here: those
-- tables do not exist until the daemon's migrations run, and MySQL refuses a
-- table-level GRANT on a missing table. run.sh applies them after the
-- migrations, from docker/mysql/web-grants.sql.

-- Read-write over the web app's own schema (accounts, audit). ALL is needed to
-- run the web migrations; at run time the app performs only DML.
CREATE USER IF NOT EXISTS ${app_user}@${host} IDENTIFIED BY ${app_pass};
GRANT ALL PRIVILEGES ON ${app_grant_db}.* TO ${app_user}@${host};

${moves}
${logger_grants}
FLUSH PRIVILEGES;
SQL
