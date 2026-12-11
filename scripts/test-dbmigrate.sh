#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Test of the migration runner (webapi/cmd/dbmigrate) against a throwaway
# MySQL, side by side with the migrate CLI it replaces (from the project
# image, $DBMIGRATE_TEST_CLI_IMAGE, default tgloggerd:latest):
#
#   a. it migrates fresh databases (the daemon's and the web's
#      migrations) to the same schema and version as the CLI;
#   b. it is a no-op on a database the CLI migrated, and finishes one the
#      CLI migrated only part of the way;
#   c. it runs the web grants pattern of run.sh (force -1, then up, with
#      x-migrations-table=web_grants_version) as a logger-like account
#      with the grants docker/mysql/init gives it, three times, leaving
#      the web's own version table alone; without GRANT OPTION the same
#      run fails with ERROR 1142, and with it the next run recovers;
#   d. it refuses a dirty database with the CLI's message and status;
#   e. a wrong password fails naming the server and database, never the
#      password;
#   f. while run.sh's run_migrate runs it, no /proc/<pid>/cmdline holds
#      the password, sampled every 20 ms; the CLI, run as run.sh used to
#      run it, is caught as a control;
#   g. lock_wait_timeout in DBMIGRATE_QUERY reaches the session;
#   h. check: lists what up would apply, and exits 3 on a dirty version,
#      a version with no file, and the lock held by a running migration;
#   i. a file whose first statement times out on a metadata lock is
#      retried until the lock is free; one whose later statement times
#      out is not, and stays dirty;
#   j. SIGTERM lets the running file finish, records it clean and
#      applies no more.
#
# The server and every tool run on an internal Docker network of their
# own (nothing published, nothing reaches the outside) under names of
# their own, so a deployment is never touched; all of it is removed on
# exit. The passwords hold '@', '/', ':' and '%'. The Go build cache is
# $TGD_TEST_GO_CACHE (default ~/.cache/tgd-webapi-go), as in
# scripts/test-web.sh.
#
# Usage: scripts/test-dbmigrate.sh   (needs Docker)
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
GO_IMAGE=golang:1.27.4
MYSQL_IMAGE=mysql:9.7.4.1@sha256:c9a3824e69ce61f18b2573ec26639904bd83e772e922439523729983d0d12330
CLI_IMAGE=${DBMIGRATE_TEST_CLI_IMAGE:-tgloggerd:latest}
CACHE=${TGD_TEST_GO_CACHE:-$HOME/.cache/tgd-webapi-go}
NAME="tgloggerd-test-dbmigrate-$$"
DB="$NAME-mysql"
NET="$NAME"
U="$(id -u):$(id -g)"
mkdir -p "${TMPDIR:-$HOME/tmp}"
WORK=$(mktemp -d "${TMPDIR:-$HOME/tmp}/test-dbmigrate.XXXXXX")

# Plain enough for the mysql image's entrypoint, which does not quote
# MYSQL_ROOT_PASSWORD, and for SQL string literals; hard for URLs.
ROOT_PW='r@o/t:p%w?#&1'
MIG_PW='m@g/r:t%41 x'
BAD_PW='wr0ng@pw/x:y%z'

cleanup() {
	docker rm -f -v "$DB" "$NAME-stop" >/dev/null 2>&1 || true
	docker network rm "$NET" >/dev/null 2>&1 || true
	rm -rf "${WORK:?}"
}
trap cleanup EXIT

fail() {
	echo "FAIL: $*" >&2
	exit 1
}

pass() { echo "ok: $*"; }

# SQL as root inside the server's container; the password comes from
# that container's own environment.
sql() {
	docker exec -i "$DB" sh -c \
		'MYSQL_PWD="$MYSQL_ROOT_PASSWORD" exec mysql -uroot -h127.0.0.1 -N -B "$@"' sh "$@"
}

# The schema of a database without what differs between two equal ones.
schema() {
	local out
	out=$(docker exec "$DB" sh -c 'MYSQL_PWD="$MYSQL_ROOT_PASSWORD" exec mysqldump \
		-uroot -h127.0.0.1 --no-data --skip-comments --skip-dump-date \
		--set-gtid-purged=OFF --single-transaction "$1"' sh "$1")
	grep -q '^CREATE TABLE' <<<"$out" || fail "no schema dumped for $1"
	sed -e 's/ AUTO_INCREMENT=[0-9]*//' <<<"$out"
}

# same_schema <db> <db>: fails the test unless both have one schema.
same_schema() {
	local a b
	a=$(schema "$1") || exit 1
	b=$(schema "$2") || exit 1
	[ "$a" = "$b" ] || fail "schema of $1 differs from $2's"
}

# An env file for the runner: dbenv <file> <user> <password> <db> [query]
dbenv() {
	printf '%s\n' "DBMIGRATE_USER=$2" "DBMIGRATE_PASSWORD=$3" \
		"DBMIGRATE_HOST=$DB" "DBMIGRATE_PORT=3306" "DBMIGRATE_DB=$4" \
		"DBMIGRATE_QUERY=${5:-}" >"$WORK/$1"
}

# The runner: dbm <env file> <args...>, output on stdout, status kept.
dbm() {
	local envf=$1
	shift
	docker run --rm --network "$NET" --user "$U" --env-file "$WORK/$envf" \
		-v "$WORK":/work -v "$ROOT":/src:ro -w /src "$GO_IMAGE" \
		/work/dbmigrate "$@" 2>&1
}

# Percent-encode for the userinfo of the CLI's URL, as run.sh did.
url_encode() {
	local LC_ALL=C s="$1" out="" c i
	for ((i = 0; i < ${#s}; i++)); do
		c="${s:i:1}"
		case "$c" in
		[A-Za-z0-9._~-]) out+="$c" ;;
		*) out+="$(printf '%%%02X' "'$c")" ;;
		esac
	done
	printf '%s' "$out"
}

# The CLI: cli <db> <args...>, as the migration user. The URL goes in
# through the environment here only to keep it off this host's process
# list; inside the container it is on migrate's command line, as run.sh
# used to put it.
cli() {
	local db=$1
	shift
	printf 'URL=mysql://mig:%s@tcp(%s:3306)/%s\n' "$(url_encode "$MIG_PW")" \
		"$DB" "$db" >"$WORK/cli.env"
	docker run --rm --network "$NET" --user "$U" --env-file "$WORK/cli.env" \
		-v "$ROOT":/src:ro -w /src --entrypoint sh "$CLI_IMAGE" \
		-c 'exec migrate -database "$URL" "$@"' sh "$@" 2>&1
}

# expect <status> <wanted status> <what> <output>
expect() {
	[ "$1" = "$2" ] || fail "$3: exit $1, wanted $2; output:
$4"
}

# The highest version in a migrations directory.
last_version() {
	ls "$ROOT/$1" | sed -n 's/^0*\([0-9][0-9]*\)_.*\.up\.sql$/\1/p' | sort -n | tail -n 1
}

TG_LAST=$(last_version migrations)
WEB_LAST=$(last_version web/migrations)

echo "== building the runner"
mkdir -p "$CACHE"
docker run --rm --network none --user "$U" -v "$ROOT":/src:ro -v "$WORK":/work \
	-v "$CACHE":/cache -w /src/webapi -e GOFLAGS=-mod=vendor -e GOPROXY=off \
	-e HOME=/cache -e GOCACHE=/cache/build -e GOMODCACHE=/cache/mod \
	"$GO_IMAGE" go build -o /work/dbmigrate ./cmd/dbmigrate

echo "== copying the CLI out of $CLI_IMAGE"
docker run --rm --network none --entrypoint cat "$CLI_IMAGE" /usr/local/bin/migrate \
	>"$WORK/migrate"
chmod 0755 "$WORK/migrate"

echo "== starting MySQL"
docker network create --internal "$NET" >/dev/null
printf 'MYSQL_ROOT_PASSWORD=%s\n' "$ROOT_PW" >"$WORK/mysql.env"
docker run -d --name "$DB" --network "$NET" --env-file "$WORK/mysql.env" \
	"$MYSQL_IMAGE" --skip-log-bin --innodb-flush-log-at-trx-commit=0 >/dev/null
# Over TCP: the image's temporary first-start server listens on the
# socket only, so this waits for the real one.
up=0
for _ in $(seq 1 180); do
	if echo 'SELECT 1' | sql >/dev/null 2>&1; then
		up=1
		break
	fi
	sleep 1
done
[ "$up" = 1 ] || fail "MySQL did not come up"

sql <<SQL
CREATE USER 'mig'@'%' IDENTIFIED BY '$MIG_PW';
GRANT ALL PRIVILEGES ON *.* TO 'mig'@'%';
CREATE USER 'web_ro'@'%' IDENTIFIED BY 'unused';
-- The logger's user as the image and docker/mysql/init leave it, except
-- for GRANT OPTION, which section c adds after showing it is needed.
CREATE USER 'lg'@'%' IDENTIFIED BY '$MIG_PW';
GRANT ALL ON \`fresh\_tg\`.* TO 'lg'@'%';
GRANT ALL ON fresh_web.web_grants_version TO 'lg'@'%';
CREATE DATABASE fresh_tg; CREATE DATABASE fresh_web;
CREATE DATABASE cli_tg; CREATE DATABASE cli_web; CREATE DATABASE half_tg;
CREATE DATABASE dirty_tg; CREATE DATABASE sample_tg; CREATE DATABASE control_tg;
CREATE DATABASE lwt; CREATE DATABASE chk; CREATE DATABASE retry; CREATE DATABASE stopped;
SQL

dbenv fresh_tg.env mig "$MIG_PW" fresh_tg
dbenv fresh_web.env mig "$MIG_PW" fresh_web
dbenv cli_tg.env mig "$MIG_PW" cli_tg
dbenv cli_web.env mig "$MIG_PW" cli_web
dbenv half_tg.env mig "$MIG_PW" half_tg
dbenv dirty_tg.env mig "$MIG_PW" dirty_tg
dbenv grants.env lg "$MIG_PW" fresh_web x-migrations-table=web_grants_version
dbenv bad.env mig "$BAD_PW" fresh_tg

echo "== a. fresh databases"
rc=0; out=$(dbm fresh_tg.env -path migrations up) || rc=$?
expect "$rc" 0 "runner up on a fresh logger database" "$out"
head -n 1 <<<"$out" | grep -qE '^1/u [a-z0-9_]+ \([0-9.]+[^)]*s\)$' ||
	fail "runner progress lines are not the CLI's: $(head -n 1 <<<"$out")"
[ "$(sql -e 'SELECT version, dirty FROM fresh_tg.schema_migrations')" = "$TG_LAST	0" ] ||
	fail "fresh_tg: schema_migrations is not at $TG_LAST, clean"
rc=0; out=$(dbm fresh_web.env -path web/migrations up) || rc=$?
expect "$rc" 0 "runner up on a fresh web database" "$out"
[ "$(sql -e 'SELECT version, dirty FROM fresh_web.schema_migrations')" = "$WEB_LAST	0" ] ||
	fail "fresh_web: schema_migrations is not at $WEB_LAST, clean"
rc=0; out=$(dbm fresh_tg.env -path migrations version) || rc=$?
expect "$rc" 0 "runner version" "$out"
[ "$out" = "$TG_LAST" ] || fail "runner version printed '$out', wanted $TG_LAST"

rc=0; out=$(cli cli_tg -path migrations up) || rc=$?
expect "$rc" 0 "CLI up on a fresh logger database" "$out"
rc=0; out=$(cli cli_web -path web/migrations up) || rc=$?
expect "$rc" 0 "CLI up on a fresh web database" "$out"
same_schema fresh_tg cli_tg
same_schema fresh_web cli_web
pass "fresh logger ($TG_LAST) and web ($WEB_LAST) databases, schemas equal to the CLI's"

echo "== b. databases the CLI migrated"
before=$(sql -e 'SELECT * FROM cli_tg.schema_migrations')
rc=0; out=$(dbm cli_tg.env -path migrations up) || rc=$?
expect "$rc" 0 "runner up on the CLI's logger database" "$out"
[ "$out" = "no change" ] || fail "runner up on the CLI's database printed: $out"
[ "$(sql -e 'SELECT * FROM cli_tg.schema_migrations')" = "$before" ] ||
	fail "runner changed the CLI's schema_migrations"
rc=0; out=$(dbm cli_web.env -path web/migrations up) || rc=$?
expect "$rc" 0 "runner up on the CLI's web database" "$out"
[ "$out" = "no change" ] || fail "runner up on the CLI's web database printed: $out"
[ "$(dbm cli_tg.env -path migrations version)" = "$(cli cli_tg -path migrations version)" ] ||
	fail "runner and CLI disagree on the version"
rc=0; out=$(cli half_tg -path migrations up 10) || rc=$?
expect "$rc" 0 "CLI up 10" "$out"
rc=0; out=$(dbm half_tg.env -path migrations up) || rc=$?
expect "$rc" 0 "runner up after the CLI's up 10" "$out"
head -n 1 <<<"$out" | grep -q '^11/u ' || fail "runner did not go on at 11: $(head -n 1 <<<"$out")"
same_schema half_tg cli_tg
pass "no-op on the CLI's databases; finishes one the CLI left at 10"

echo "== c. web grants pattern"
mkdir -p "$WORK/grants"
sed -e 's/@TG_DB_NAME@/fresh_tg/g' -e 's/@WEB_DB_RO_USER@/web_ro/g' \
	-e 's/@DB_CLIENT_HOST@/%/g' \
	"$ROOT/docker/mysql/web-grants.sql" >"$WORK/grants/1_web_grants.up.sql"
rc=0; out=$(dbm grants.env -path /work/grants up) || rc=$?
[ "$rc" != 0 ] || fail "grants applied without GRANT OPTION: $out"
grep -q 'Error 1142' <<<"$out" || fail "grants without GRANT OPTION failed for another reason: $out"
sql -e "SHOW GRANTS FOR 'web_ro'@'%'" | grep -q 'fresh_tg' &&
	fail "web_ro got a grant from a run without GRANT OPTION"
sql -e "GRANT GRANT OPTION ON \`fresh\\_tg\`.* TO 'lg'@'%'"
for round in 1 2; do
	rc=0; out=$(dbm grants.env -path /work/grants force -- -1) || rc=$?
	expect "$rc" 0 "grants round $round: force -- -1" "$out"
	rc=0; out=$(dbm grants.env -path /work/grants up) || rc=$?
	expect "$rc" 0 "grants round $round: up" "$out"
	grep -q '^1/u web_grants ' <<<"$out" || fail "grants round $round: file not applied: $out"
done
rc=0; out=$(dbm grants.env -path /work/grants force -1) || rc=$?
expect "$rc" 0 "force -1 without --" "$out"
rc=0; out=$(dbm grants.env -path /work/grants up) || rc=$?
expect "$rc" 0 "grants round 3: up" "$out"
[ "$(sql -e 'SELECT version, dirty FROM fresh_web.web_grants_version')" = "1	0" ] ||
	fail "web_grants_version is not at 1, clean"
[ "$(sql -e 'SELECT version, dirty FROM fresh_web.schema_migrations')" = "$WEB_LAST	0" ] ||
	fail "the grants run touched the web's schema_migrations"
sql -e "SHOW GRANTS FOR 'web_ro'@'%'" | grep -q 'fresh_tg`.`telegram_discord_webhooks' ||
	fail "web_ro did not get its grants"
sql -e "SHOW GRANTS FOR 'web_ro'@'%'" | grep -qE 'UPDATE \(`note`\).* ON `fresh_tg`\.`telegram_public_groups`' ||
	fail "web_ro did not get its column grant"
pass "grants refused (1142) without GRANT OPTION; with it applied three times as the logger, web's own version table untouched"

echo "== d. dirty database"
rc=0; out=$(cli dirty_tg -path migrations up 3) || rc=$?
expect "$rc" 0 "CLI up 3" "$out"
sql -e 'UPDATE dirty_tg.schema_migrations SET dirty = 1'
rc=0; mine=$(dbm dirty_tg.env -path migrations up) || rc=$?
rc_cli=0; theirs=$(cli dirty_tg -path migrations up) || rc_cli=$?
expect "$rc" "$rc_cli" "runner on a dirty database (CLI: $theirs)" "$mine"
[ "$rc" != 0 ] || fail "runner accepted a dirty database"
[ "$mine" = "$theirs" ] || fail "dirty: runner said '$mine', CLI said '$theirs'"
[ "$(dbm dirty_tg.env -path migrations version)" = "$(cli dirty_tg -path migrations version)" ] ||
	fail "runner and CLI disagree on a dirty version"
[ "$(sql -e 'SELECT version, dirty FROM dirty_tg.schema_migrations')" = "3	1" ] ||
	fail "the dirty database was changed"
pass "dirty database refused: $mine (exit $rc)"

echo "== e. wrong password"
rc=0; out=$(dbm bad.env -path migrations up) || rc=$?
expect "$rc" 1 "runner with a wrong password" "$out"
grep -qF "$BAD_PW" <<<"$out" && fail "the wrong password was printed: $out"
grep -qF "$(url_encode "$BAD_PW")" <<<"$out" && fail "the wrong password was printed encoded: $out"
grep -qF "$DB:3306/fresh_tg" <<<"$out" || fail "the error does not name the server and database: $out"
pass "wrong password refused: $out"

echo "== f. /proc sampling"
cat >"$WORK/sample.sh" <<'EOF'
set -euo pipefail
# The password percent-encoded, as URLs hold it: every byte (the
# control's URL), or only what is not unreserved (run.sh's old URL).
# Both are matched ignoring case.
enc=$(printf '%s' "$PW" | od -An -tx1 | tr -d ' \n' | sed 's/../%&/g')
min=""
for ((i = 0; i < ${#PW}; i++)); do
	c="${PW:i:1}"
	case "$c" in
	[A-Za-z0-9._~-]) min+="$c" ;;
	*) min+="$(LC_ALL=C printf '%%%02x' "'$c")" ;;
	esac
done
enc="${enc,,}" min="${min,,}"
# sample <marker> <result file>: every 20 ms until /work/stop exists,
# read every process's command line; count the samples, those in which
# a process whose command line holds <marker> was running, and those in
# which any command line held the password, raw or encoded.
sample() {
	local n=0 seen=0 hits=0 f s line saw hit
	while [ ! -e /work/stop ]; do
		saw=0 hit=0
		for f in /proc/[0-9]*/cmdline; do
			mapfile -d '' -t s <"$f" 2>/dev/null || continue
			line="${s[*]}"
			[[ "$line" == *"$1"* ]] && saw=1
			[[ "$line" == *"$PW"* || "${line,,}" == *"$enc"* ||
				"${line,,}" == *"$min"* ]] && hit=1
		done
		n=$((n + 1)) seen=$((seen + saw)) hits=$((hits + hit))
		sleep 0.02
	done
	echo "$n $seen $hits" >"$2"
}
measure() {
	local marker=$1 result=$2
	shift 2
	rm -f /work/stop
	sample "$marker" "$result" &
	local pid=$! rc=0
	sleep 0.1
	"$@" >/dev/null 2>&1 || rc=$?
	touch /work/stop
	wait "$pid"
	echo "$rc $(cat "$result")"
}
control() {
	/work/migrate -path /src/migrations \
		-database "mysql://mig:${enc}@tcp(${HOST}:3306)/control_tg" up
}
# The runner as run.sh runs it: through run.sh's own run_migrate, with
# the functions it uses, all taken out of the script, and the runner
# built above. A run.sh that still ran the CLI would find it on PATH and
# fail the test.
eval "$(sed -n '/^[a-z_]*() {/,/^}/p' /src/run.sh)"
DBMIGRATE_BIN=/work/dbmigrate
PATH="/work:$PATH"
runner() {
	run_migrate mig "$PW" "$HOST" 3306 sample_tg "" -path /src/migrations up
}
echo "control $(measure /work/migrate /work/control.res control)"
echo "runner $(measure migrate /work/runner.res runner)"
EOF
printf '%s\n' "PW=$MIG_PW" "HOST=$DB" >"$WORK/sample.env"
res=$(docker run --rm --network "$NET" --user "$U" --env-file "$WORK/sample.env" \
	-v "$WORK":/work -v "$ROOT":/src:ro -w /src "$GO_IMAGE" bash /work/sample.sh)
echo "$res"
read -r _ c_rc c_n c_seen c_hits <<<"$(grep '^control ' <<<"$res")"
read -r _ r_rc r_n r_seen r_hits <<<"$(grep '^runner ' <<<"$res")"
[ "$c_rc" = 0 ] && [ "$r_rc" = 0 ] || fail "a sampled run failed"
[ "$c_hits" -gt 0 ] || fail "the control: the CLI's password was never seen; the sampler is broken"
[ "$r_seen" -ge 3 ] || fail "the runner was seen in only $r_seen samples; the run was too short to tell"
[ "$r_hits" = 0 ] || fail "the password was on a command line in $r_hits samples during the runner's run"
[ "$(sql -e 'SELECT version FROM sample_tg.schema_migrations')" = "$TG_LAST" ] ||
	fail "the sampled run did not migrate"
pass "runner: $r_n samples, running in $r_seen, password in none; CLI control: password in $c_hits of $c_n"

# mig <dir> <version> <name> <up SQL>: a migration for the tests below.
mig() {
	mkdir -p "$WORK/$1"
	printf '%s\n' "$4" >"$WORK/$1/$(printf '%06d' "$2")_$3.up.sql"
	printf 'DO 0;\n' >"$WORK/$1/$(printf '%06d' "$2")_$3.down.sql"
}

# wait_sleeping <db>: until a DO SLEEP of the tests runs in <db>.
wait_sleeping() {
	local i
	for i in $(seq 1 100); do
		[ "$(sql -e "SELECT COUNT(*) FROM information_schema.PROCESSLIST
			WHERE DB = '$1' AND INFO LIKE 'DO SLEEP%'")" -ge 1 ] && return 0
		sleep 0.2
	done
	fail "no migration started sleeping in $1"
}

echo "== g. lock_wait_timeout"
mig lwt 1 probe 'CREATE TABLE probe AS SELECT @@session.lock_wait_timeout AS v;'
dbenv lwt.env mig "$MIG_PW" lwt lock_wait_timeout=7
rc=0; out=$(dbm lwt.env -path /work/lwt up) || rc=$?
expect "$rc" 0 "up with lock_wait_timeout" "$out"
[ "$(sql -e 'SELECT v FROM lwt.probe')" = 7 ] || fail "lock_wait_timeout did not reach the session"
pass "lock_wait_timeout=7 set in the migration's session"

echo "== h. check"
mig chk 1 a 'CREATE TABLE a (id INT);'
mig chk 2 slow 'DO SLEEP(15);'
dbenv chk.env mig "$MIG_PW" chk
rc=0; out=$(dbm chk.env -path /work/chk check) || rc=$?
expect "$rc" 0 "check on a fresh database" "$out"
[ "$out" = "no version, to apply: 1 2" ] || fail "check on a fresh database said: $out"
dbm chk.env -path /work/chk up >/dev/null
rc=0; out=$(dbm chk.env -path /work/chk check) || rc=$?
[ "$rc.$out" = "0.version 2, up to date" ] || fail "check up to date: exit $rc: $out"
sql -e 'UPDATE chk.schema_migrations SET dirty = 1'
rc=0; out=$(dbm chk.env -path /work/chk check) || rc=$?
expect "$rc" 3 "check on a dirty version" "$out"
grep -q 'Dirty database version 2' <<<"$out" || fail "check dirty said: $out"
sql -e 'UPDATE chk.schema_migrations SET dirty = 0, version = 9'
rc=0; out=$(dbm chk.env -path /work/chk check) || rc=$?
expect "$rc" 3 "check on a database newer than the files" "$out"
grep -q 'no migration found for version 9: the database is newer' <<<"$out" ||
	fail "check newer said: $out"
sql -e 'UPDATE chk.schema_migrations SET version = 1'
dbm chk.env -path /work/chk up >/dev/null &
pid=$!
wait_sleeping chk
rc=0; out=$(dbm chk.env -path /work/chk check) || rc=$?
wait "$pid"
expect "$rc" 3 "check while a migration runs" "$out"
grep -q "can't acquire lock" <<<"$out" || fail "check with the lock held said: $out"
pass "check: pending list, and exit 3 on dirty, newer and locked"

echo "== i. lock wait timeout retries"
sql -e 'CREATE TABLE retry.t (id INT); CREATE TABLE retry.u (id INT)'
mig retry 1 first 'ALTER TABLE t ADD COLUMN c INT, ALGORITHM=INSTANT; CREATE TABLE t2 (id INT);'
dbenv retry.env mig "$MIG_PW" retry lock_wait_timeout=1
sql -e 'START TRANSACTION; SELECT * FROM retry.t; DO SLEEP(8); COMMIT' >/dev/null &
pid=$!
sleep 1
rc=0; out=$(dbm retry.env -path /work/retry up) || rc=$?
wait "$pid"
expect "$rc" 0 "up through a held lock" "$out"
grep -q 'migration 1 timed out waiting for a lock before it changed anything' <<<"$out" ||
	fail "migration 1 was not retried: $out"
[ "$(sql -e 'SELECT COUNT(*) FROM information_schema.COLUMNS
	WHERE TABLE_SCHEMA = "retry" AND TABLE_NAME = "t" AND COLUMN_NAME = "c"')" = 1 ] ||
	fail "migration 1 was not applied after the retries"
mig retry 2 later 'CREATE TABLE t3 (id INT); ALTER TABLE u ADD COLUMN c INT, ALGORITHM=INSTANT;'
sql -e 'START TRANSACTION; SELECT * FROM retry.u; DO SLEEP(4); COMMIT' >/dev/null &
pid=$!
sleep 1
rc=0; out=$(dbm retry.env -path /work/retry up) || rc=$?
wait "$pid"
expect "$rc" 1 "up with a later statement timing out" "$out"
grep -q 'timed out waiting for a lock before' <<<"$out" && fail "migration 2 was retried: $out"
[ "$(sql -e 'SELECT version, dirty FROM retry.schema_migrations')" = "2	1" ] ||
	fail "migration 2 did not stay dirty"
pass "first statement retried through the lock; a later one not, left dirty"

echo "== j. SIGTERM"
mig stopped 1 slow 'DO SLEEP(4);'
mig stopped 2 after 'CREATE TABLE after_stop (id INT);'
dbenv stopped.env mig "$MIG_PW" stopped
docker run --rm --name "$NAME-stop" --network "$NET" --user "$U" --env-file "$WORK/stopped.env" \
	-v "$WORK":/work "$GO_IMAGE" /work/dbmigrate -path /work/stopped up >"$WORK/stopped.out" 2>&1 &
pid=$!
wait_sleeping stopped
docker kill -s TERM "$NAME-stop" >/dev/null
rc=0; wait "$pid" || rc=$?
expect "$rc" 0 "up stopped with SIGTERM" "$(cat "$WORK/stopped.out")"
[ "$(sql -e 'SELECT version, dirty FROM stopped.schema_migrations')" = "1	0" ] ||
	fail "SIGTERM: not stopped clean after the running file: $(cat "$WORK/stopped.out")"
pass "SIGTERM: the running file finished clean, the next not started"
