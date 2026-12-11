#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Test the MySQL first-initialization hook (docker/mysql/init) against a
# throwaway server: credentials holding quotes, backslashes, backquotes,
# `$` and SQL must create exactly the users and databases they name, and
# sign in with exactly the passwords given. Database names hold an
# underscore, which a grant reads as a LIKE wildcard unless escaped: the
# grants must reach exactly the databases named, not lookalikes. The
# logger's user may grant on its own database, and nowhere else.
#
# The server runs with no network and no volume, under a name of its own,
# and is removed when the test ends, so a deployment is never touched.
# The MYSQL_* values stay plain: the image's own entrypoint does not
# quote them (env/mysql-init.env.example says so).
#
# Usage: scripts/test-mysql-init.sh   (needs Docker)
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
NAME="tgloggerd-test-mysql-init-$$"
IMAGE=mysql:9.7.4.1@sha256:c9a3824e69ce61f18b2573ec26639904bd83e772e922439523729983d0d12330
WORK=$(mktemp -d "${TMPDIR:-$HOME/tmp}/test-mysql-init.XXXXXX")
cleanup() {
	docker rm -f -v "$NAME" >/dev/null 2>&1 || true
	rm -rf "${WORK:?}"
}
trap cleanup EXIT

fail() {
	echo "FAIL: $*" >&2
	exit 1
}

# Written byte for byte: docker's --env-file takes the rest of the line.
cat >"$WORK/env" <<'EOF'
MYSQL_ROOT_PASSWORD=test-root
MYSQL_DATABASE=tg_logger
MYSQL_USER=tgloggerd
MYSQL_PASSWORD=test-logger
WEB_DB_RO_USER=web'ro
WEB_DB_RO_PASSWORD=ro'p\a"ss$HOME`id`;--
WEB_DB_APP_USER=web_app
WEB_DB_APP_PASSWORD=ap\'p'; DROP USER root; --
WEB_DB_APP_NAME=tg`web_db
EOF
val() { sed -n "s/^$1=//p" "$WORK/env"; }

# The image's entrypoint reads the hook directory as the mysql account
# (uid 999), not as the checkout's owner, and on an empty data directory
# it stops before initializing anything when it cannot: MySQL then
# crash-loops with no databases or users. Git keeps no directory modes,
# so a checkout made under a strict umask (077) gets a 0700 directory
# that fails this way. Check the modes first, with a message that says
# what to fix, rather than wait for a server that never comes up.
INIT="$ROOT/docker/mysql/init"
bad=$(find "$INIT" \( \( -type d ! -perm -o=rx \) -o \( -type f ! -perm -o=r \) \
	-o \( -type f -perm /111 ! -perm -o=x \) \) -printf '%m %p\n')
[ -z "$bad" ] || fail "MySQL (uid 999) cannot read the init hook; give others read
access, and search or execute where the owner has it (chmod -R o+rX $INIT):
$bad"

docker run -d --name "$NAME" --network none --env-file "$WORK/env" \
	-v "$INIT:/docker-entrypoint-initdb.d:ro" "$IMAGE" >/dev/null
if ! timeout 300 bash -c "until docker logs '$NAME' 2>&1 | grep -q 'ready for connections.*port: 3306'; do
	docker inspect -f '{{.State.Running}}' '$NAME' | grep -qx true || exit 1; sleep 2; done"; then
	docker logs "$NAME" 2>&1 | tail -20 >&2
	fail "the server did not come up (the init hook failed?)"
fi

# q USER PASSWORD SQL: the answer, signed in over TCP as USER. --raw
# prints a backslash as itself, not doubled, as in an escaped grant.
q() {
	docker exec -e MYSQL_PWD="$2" "$NAME" \
		mysql --protocol=tcp -h127.0.0.1 -u"$1" -N --raw -e "$3"
}

ro_user=$(val WEB_DB_RO_USER)
[ "$(q "$ro_user" "$(val WEB_DB_RO_PASSWORD)" 'SELECT CURRENT_USER()')" = "$ro_user@%" ] ||
	fail "the read-only user does not sign in with its password"
q "$ro_user" "$(val WEB_DB_RO_PASSWORD)" 'SHOW GRANTS' | grep -qF 'GRANT SELECT ON `tg\_logger`.*' ||
	fail "the read-only user lacks SELECT on the logger's database"
[ "$(q web_app "$(val WEB_DB_APP_PASSWORD)" 'SELECT CURRENT_USER()')" = "web_app@%" ] ||
	fail "the app user does not sign in with its password"
q web_app "$(val WEB_DB_APP_PASSWORD)" 'SHOW GRANTS' | grep -qF 'GRANT ALL PRIVILEGES ON `tg``web\_db`.*' ||
	fail "the app user lacks its own database"
if q web_app wrong 'SELECT 1' >/dev/null 2>&1; then
	fail "a wrong password signs in"
fi
q root test-root "SELECT COUNT(*) FROM mysql.user WHERE user = 'root'" | grep -qx '[12]' ||
	fail "root is gone: a password ran as SQL"
q root test-root 'SHOW DATABASES' | grep -qxF 'tg`web_db' ||
	fail "the web's database was not created under its name"

# Lookalikes: names that differ from the granted ones only where the
# underscore stands. An unescaped grant would let the app user create
# (and drop) such a database, and the read-only user read one.
out=$(q web_app "$(val WEB_DB_APP_PASSWORD)" 'CREATE DATABASE `tg``webxdb`' 2>&1) &&
	fail "the app user created a lookalike database (its grant is a wildcard)"
grep -q 'ERROR 1044' <<<"$out" ||
	fail "the app user's lookalike CREATE DATABASE failed for another reason: $out"
q root test-root 'CREATE DATABASE `tgxlogger`; CREATE TABLE `tgxlogger`.t (i INT)'
out=$(q "$ro_user" "$(val WEB_DB_RO_PASSWORD)" 'SELECT * FROM `tgxlogger`.t' 2>&1) &&
	fail "the read-only user reads a lookalike database (its grant is a wildcard)"
grep -qE 'ERROR (1044|1142)' <<<"$out" ||
	fail "the read-only user's lookalike SELECT failed for another reason: $out"
echo "OK: the init hook quotes every value and escapes grant wildcards"

# The logger's user applies docker/mysql/web-grants.sql (run.sh), so it
# holds GRANT OPTION on its own database, and only there: not globally,
# and not on a lookalike or the web's database, where it may only keep
# the table that records the grants step.
lg() { q tgloggerd test-logger "$1"; }
grants=$(lg 'SHOW GRANTS')
grep -qF 'GRANT ALL PRIVILEGES ON `tg\_logger`.* TO `tgloggerd`@`%` WITH GRANT OPTION' <<<"$grants" ||
	fail "the logger's user lacks GRANT OPTION on its database: $grants"
grep -F 'ON *.*' <<<"$grants" | grep -q 'GRANT OPTION' &&
	fail "the logger's user has GRANT OPTION on *.*: $grants"
[ "$(q root test-root "SELECT Grant_priv FROM mysql.user WHERE user = 'tgloggerd'")" = N ] ||
	fail "the logger's user has the global grant privilege"
lg 'CREATE TABLE `tg_logger`.t (i INT); GRANT SELECT ON `tg_logger`.t TO '"'web''ro'"'@'"'%'" ||
	fail "the logger's user cannot grant on a table of its database"
out=$(lg 'GRANT SELECT ON `tgxlogger`.t TO '"'web''ro'"'@'"'%'" 2>&1) &&
	fail "the logger's user granted on a lookalike database"
grep -qE 'ERROR (1044|1142)' <<<"$out" ||
	fail "the logger's lookalike GRANT failed for another reason: $out"
lg 'CREATE TABLE `tg``web_db`.web_grants_version (version BIGINT); DROP TABLE `tg``web_db`.web_grants_version' ||
	fail "the logger's user cannot keep web_grants_version in the web's database"
out=$(lg 'CREATE TABLE `tg``web_db`.other (i INT)' 2>&1) &&
	fail "the logger's user creates any table in the web's database"
grep -qE 'ERROR (1044|1142)' <<<"$out" ||
	fail "the logger's CREATE TABLE in the web's database failed for another reason: $out"
echo "OK: the logger's user may grant on its own database only"

# TG_DB_CLIENT_HOST: the web's users are created with it, and the image's
# root@'%' and MYSQL_USER@'%' move to it, and no account is left with '%'
# (MySQL turns a client away at its host check unless some account's host
# matches its address in a form it checks there, which neither a prefix
# length such as /24 nor a full-host netmask is). The test signs in from
# inside the container, over TCP from 127.0.0.1, so its /24 is the host.
docker rm -f -v "$NAME" >/dev/null
echo "TG_DB_CLIENT_HOST=127.0.0.0/255.255.255.0" >>"$WORK/env"
docker run -d --name "$NAME" --network none --env-file "$WORK/env" \
	-v "$INIT:/docker-entrypoint-initdb.d:ro" "$IMAGE" >/dev/null
if ! timeout 300 bash -c "until docker logs '$NAME' 2>&1 | grep -q 'ready for connections.*port: 3306'; do
	docker inspect -f '{{.State.Running}}' '$NAME' | grep -qx true || exit 1; sleep 2; done"; then
	docker logs "$NAME" 2>&1 | tail -20 >&2
	fail "the server did not come up with TG_DB_CLIENT_HOST set"
fi
hosts=$(q root test-root "SELECT CONCAT(user, '@', host) FROM mysql.user
	WHERE user IN ('root', 'tgloggerd', 'web''ro', 'web_app') AND host <> 'localhost'
	ORDER BY user" | tr '\n' ' ')
[ "$hosts" = "root@127.0.0.0/255.255.255.0 tgloggerd@127.0.0.0/255.255.255.0 web'ro@127.0.0.0/255.255.255.0 web_app@127.0.0.0/255.255.255.0 " ] ||
	fail "the accounts are not limited to TG_DB_CLIENT_HOST: $hosts"
[ "$(q "$ro_user" "$(val WEB_DB_RO_PASSWORD)" 'SELECT CURRENT_USER()')" = "$ro_user@127.0.0.0/255.255.255.0" ] ||
	fail "the read-only user does not sign in from TG_DB_CLIENT_HOST"
q "$ro_user" "$(val WEB_DB_RO_PASSWORD)" 'SHOW GRANTS' | grep -qF 'GRANT SELECT ON `tg\_logger`.*' ||
	fail "the read-only user lost its grant with TG_DB_CLIENT_HOST"
[ "$(q tgloggerd test-logger 'SELECT CURRENT_USER()')" = "tgloggerd@127.0.0.0/255.255.255.0" ] ||
	fail "the logger's user does not sign in from TG_DB_CLIENT_HOST"
q tgloggerd test-logger 'SHOW GRANTS' | grep -qE 'ON `tg\\?_logger`\.\*' ||
	fail "the logger's user lost its database with TG_DB_CLIENT_HOST"
q tgloggerd test-logger 'SHOW GRANTS' |
	grep -qF 'ON `tg\_logger`.* TO `tgloggerd`@`127.0.0.0/255.255.255.0` WITH GRANT OPTION' ||
	fail "the logger's user lacks GRANT OPTION with TG_DB_CLIENT_HOST"
q tgloggerd test-logger 'SHOW GRANTS' |
	grep -qF 'ON `tg``web_db`.`web_grants_version` TO `tgloggerd`@`127.0.0.0/255.255.255.0`' ||
	fail "the logger's user lacks web_grants_version with TG_DB_CLIENT_HOST"
echo "OK: TG_DB_CLIENT_HOST limits every account to the host given"
