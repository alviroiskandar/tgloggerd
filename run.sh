#!/usr/bin/env bash
#
# Unified container entrypoint for tgloggerd.
#
# It initializes the vendored git submodules the requested component needs,
# builds it (incrementally, into a bind-mounted build/ directory), applies the
# database migrations, and then execs the binary. All configuration comes from
# the environment -- see env/README.
#
# Usage: run.sh <daemon|web|discord|webapi>
#        run.sh migrate <daemon|web> <check|up|force V>
#
#   daemon  Build and run the logger daemon (src/, build/). On first login it
#           prompts on stdin for the phone number, code and 2FA password, so
#           run it interactively the first time: `docker compose run --rm
#           tgloggerd`.
#   web     Build and run the web interface (web/, web/build/).
#   discord Build and run discordd, the Discord daemon: logs Discord
#           messages and forwards them to Telegram. Shares build/ with
#           the daemon so TDLib is compiled only once.
#   webapi  Build and run the Go web service (webapi/, webapi/build/), which
#           serves the JSON API under /api/ beside the web interface.
#   migrate Repair the daemon's or the web's migration state by hand, with
#           nothing else built or started: check it, apply the pending
#           migrations, or force the recorded version. For a container
#           that restarts because its migrations cannot run; see
#           "Recovery" in migrations/README.
#
set -euo pipefail

MODE="${1:-daemon}"

# This script lives at the repository root, which is the bind mount; run
# everything from there so the relative paths below (build/, migrations/, ...)
# and the *_DIR environment variables resolve consistently for both modes.
cd "$(dirname "$(readlink -f "$0")")"

# Every app container runs this script as the checkout's owner and writes
# into the bind mount: builds, the TDLib data, the file store, logs. With
# the image's default umask (022) all of that comes out readable by every
# local account. 027 keeps new files and directories to the owner and its
# group; each service that reads them (the web services serving blobs,
# the stills and render services) runs as the same uid. The processes
# exec'd below inherit it. Files that already exist keep their modes.
umask 027

# Old modes are not fixed here, but a world-writable checkout or store
# lets any local account change the source this script compiles and
# runs, or the files the web serves. Such modes have come from copies
# made on the host before, so say so at every start.
warn_world_writable() {
	local p
	for p in . "${TG_STORAGE_DIR:-${WEB_STORAGE_DIR:-data/storage/files}}"; do
		if [ -d "$p" ] && [ -n "$(find "$p" -maxdepth 0 -perm -o+w)" ]; then
			echo "run.sh: WARNING: $(readlink -f "$p") is world-writable (mode $(stat -c %a "$p")); remove that with chmod o-w" >&2
		fi
	done
}
warn_world_writable

# The container may run as a uid with no /etc/passwd entry (see TG_UID in the
# compose file), in which case HOME defaults to "/" and is not writable. Point
# it somewhere writable so `git config --global` below can store its config.
if [ ! -w "${HOME:-/}" ]; then
	export HOME=/tmp
fi

log() { printf '\n\033[1;32m=== %s ===\033[0m\n' "$*"; }

# A stop (docker stop, a deploy recreating the container) sends SIGTERM to
# this script, which runs as PID 1 until it execs the service. Without a
# trap PID 1 ignores the signal, so a migration ran on until Docker killed
# the container at the end of its stop timeout, leaving the version dirty
# although MySQL usually finished the statement without its client. With
# the trap the long steps run in the background (run_stoppable,
# run_migrate) so the signal is seen at once: a build is abandoned, and a
# running migration is told to stop after the file it is on (the runner
# finishes the file, records a clean version and exits). Either way the
# script then exits instead of starting the service. A stop timeout
# shorter than that file still kills it half-way; the next start then
# finds the version dirty and says so (check_migrations).
STOP_REQUESTED=0
MIGRATE_PID=
on_stop() {
	STOP_REQUESTED=1
	if [ -n "$MIGRATE_PID" ]; then
		echo "run.sh: stop requested: finishing the migration that is running, then stopping" >&2
		kill -INT "$MIGRATE_PID" 2>/dev/null || true
	fi
}
trap on_stop TERM INT

# Exit if a stop was asked for while a step ran in the foreground.
stop_if_requested() {
	if [ "$STOP_REQUESTED" = 1 ]; then
		echo "run.sh: stopped before starting ${MODE}" >&2
		exit 143
	fi
}

# Run a step that a stop may cut short, such as a build, in the
# background and wait for it; on a stop, exit at once. What the step
# started ends with the container (this script is its PID 1).
run_stoppable() {
	"$@" &
	local pid=$! rc=0
	wait "$pid" || rc=$?
	stop_if_requested
	return "$rc"
}

NPROC="$(nproc)"

# Compile without starving the rest of the host. nice needs no privileges;
# swallow a failure just in case it is unavailable.
build_cmd() { nice -n 19 bash -c "$1" || bash -c "$1"; }

# The daemon and discordd containers build in the SAME tree (build/, so TDLib
# is compiled once). Two cmake processes configuring one tree concurrently
# corrupt its cache -- seen in practice as compiler-identification files
# written with an empty COMPILER_ID, after which every later configure
# trusts the cache, skips re-identification, and dies on TDLib's "Compiler
# isn't supported" check. Both containers being (re)created by one
# `docker compose up` is exactly when they configure at the same time, so
# one lock, held for the whole configure+build: whoever comes second waits,
# then reuses everything the first one compiled.
build_locked() {
	(
		exec 9> .git/tgld-build.lock
		flock 9
		# The cache inspection runs under the lock too: checking another
		# container's half-written identification files would itself
		# misread them as corrupt.
		prepare_build_dir "$1"
		build_cmd "$2"
	)
}

# cmake bakes absolute paths into <dir>/CMakeCache.txt. If the directory was
# configured for a different path -- e.g. a native `cmake -B build` run on the
# host before switching to this container, where the same files are mounted at
# a different location -- cmake refuses to reuse the cache. Detect that and
# start clean so the build is not wedged.
prepare_build_dir() {
	local dir="$1" cache="$1/CMakeCache.txt"
	[ -f "$cache" ] || return 0
	if ! grep -qxF "CMAKE_CACHEFILE_DIR:INTERNAL=${PWD}/${dir}" "$cache"; then
		log "Discarding stale CMake cache in ${dir}/ (configured for another path)"
		rm -rf "$dir"
		return 0
	fi
	# Recover from the corruption described above build_locked: an
	# identification file recording an empty compiler id wedges every
	# subsequent configure. Dropping only CMakeFiles/<cmake-version>/
	# makes cmake re-identify the toolchain and reconfigure while the
	# compiled objects stay valid, so recovery is an incremental build,
	# not a from-scratch TDLib compile.
	local idfile
	for idfile in "$dir"/CMakeFiles/*/CMakeCXXCompiler.cmake; do
		[ -f "$idfile" ] || continue
		if grep -q 'COMPILER_ID ""' "$idfile"; then
			log "Discarding corrupted compiler identification in ${idfile%/*}/"
			rm -rf "${idfile%/*}"
		fi
	done
}

# Populate the submodules a component builds from. A fresh checkout leaves them
# empty, so cmake would fail with "does not contain a CMakeLists.txt file".
# Serialize with a lock on the shared .git so the daemon and web containers,
# which may both start cold, do not race on the git index.
ensure_submodules() {
	local need=0 p
	for p in "$@"; do
		[ -e "$p/CMakeLists.txt" ] || need=1
	done
	[ "$need" -eq 0 ] && return 0

	# This container runs as root while the bind-mounted tree is owned by the
	# host user; without this git refuses to operate ("dubious ownership").
	git config --global --add safe.directory '*' 2>/dev/null || true

	log "Initializing git submodules: $*"
	flock .git/tgld-submodule.lock \
		git submodule update --init --recursive "$@"
}

# Block until the MySQL server accepts TCP connections. migrate and the app
# both retry, but waiting here keeps the logs clean and the migration ordering
# deterministic.
wait_for_mysql() {
	local host="$1" port="$2" i
	log "Waiting for MySQL at ${host}:${port}"
	for i in $(seq 1 60); do
		stop_if_requested
		if (exec 3<>"/dev/tcp/${host}/${port}") 2>/dev/null; then
			exec 3>&- 3<&-
			return 0
		fi
		sleep 2
	done
	echo "run.sh: MySQL at ${host}:${port} did not come up" >&2
	return 1
}

# Copy stdin to stdout with every occurrence of each non-empty argument
# replaced by "***".
mask() {
	local line a
	while IFS= read -r line || [ -n "$line" ]; do
		for a in "$@"; do
			[ -n "$a" ] && line="${line//"$a"/***}"
		done
		printf '%s\n' "$line"
	done
}

# The migration runner (webapi/cmd/dbmigrate), built by build_dbmigrate.
DBMIGRATE_BIN="${DBMIGRATE_BIN:-webapi/build/dbmigrate}"

# Build the migration runner like the webapi mode builds the service:
# from vendor/ only, with the build cache in the bind-mounted
# webapi/build/. The daemon and web containers may build it at the same
# time, and run it while the other rebuilds, so each links into a
# directory of its own and renames the result into place: a copy already
# running keeps its file.
build_dbmigrate() {
	log "Building the migration runner"
	mkdir -p webapi/build
	local tmp
	tmp="$(mktemp -d webapi/build/dbmigrate.XXXXXX)"
	if ! GOFLAGS=-mod=vendor GOPROXY=off GOCACHE="${PWD}/webapi/build/cache" \
		build_cmd "cd webapi && go build -o '${PWD}/${tmp}/dbmigrate' ./cmd/dbmigrate"; then
		rmdir "${tmp:?}"
		return 1
	fi
	mv -f "${tmp}/dbmigrate" webapi/build/dbmigrate
	rmdir "${tmp:?}"
}

# Run the migrations against MySQL: run_migrate <user> <password> <host>
# <port> <database> <query> <dbmigrate args...>. <query> is what the
# migrate CLI took as its database URL's query string, without the '?',
# or empty. The connection reaches the runner in its environment, set
# for its process alone, and never on its command line: a process's
# arguments are readable by every local account (ps, /proc/<pid>/cmdline),
# its environment only by its own user and root. The runner never prints
# the password; it is masked in its output anyway, as a second line of
# defence. Returns the runner's exit status.
#
# The runner runs in the background, its output through a FIFO into
# mask, so that a stop reaches this script while it waits and on_stop
# can tell the runner (MIGRATE_PID) to stop after its current file.
run_migrate() {
	local user="$1" pw="$2" host="$3" port="$4" db="$5" query="$6"
	shift 6
	local fifo rc=0 mpid
	fifo="$(mktemp -d)"
	mkfifo "${fifo}/out"
	mask "$pw" <"${fifo}/out" &
	mpid=$!
	DBMIGRATE_USER="$user" DBMIGRATE_PASSWORD="$pw" \
		DBMIGRATE_HOST="$host" DBMIGRATE_PORT="$port" \
		DBMIGRATE_DB="$db" DBMIGRATE_QUERY="$query" \
		"$DBMIGRATE_BIN" "$@" >"${fifo}/out" 2>&1 &
	MIGRATE_PID=$!
	wait_child "$MIGRATE_PID" || rc=$?
	MIGRATE_PID=
	wait_child "$mpid" || true
	rm -rf "${fifo:?}"
	return "$rc"
}

# wait_child <pid>: wait for a child to end and return its status. A
# trapped signal interrupts wait (status above 128) while the child
# still runs; wait again then.
wait_child() {
	local rc
	while :; do
		rc=0
		wait "$1" || rc=$?
		if [ "$rc" -gt 128 ] && kill -0 "$1" 2>/dev/null; then
			continue
		fi
		return "$rc"
	done
}

# A migration's DDL waits for its table's metadata lock behind any open
# transaction or long query on the table, and every later query on the
# table queues behind the waiting DDL. MySQL's default lock_wait_timeout
# is a year; the migration sessions use this many seconds, so a blocked
# change gives up quickly and lets the queue go. The runner retries a
# file whose first statement timed out, which changed nothing, a few
# times before it fails (webapi/cmd/dbmigrate); a timeout later in a file
# leaves the version dirty, like any other failure.
MIGRATE_LOCK_WAIT_TIMEOUT=10
MIGRATE_QUERY="lock_wait_timeout=${MIGRATE_LOCK_WAIT_TIMEOUT}"

# The pointer printed when the migrations cannot run.
recovery_hint() {
	echo "run.sh: the $1 migrations cannot run until this is repaired by hand: see \"Recovery\" in migrations/README" >&2
}

# check_migrations <what> <user> <password> <host> <port> <database>
# <dir>: before anything is built, find out whether the migrations can
# run at all. A dirty version, a version with no file in <dir> (the
# database is newer than this checkout) or a lock held by another
# migration (one still running) need a person: retrying cannot fix
# them, so exit at once. Docker's restart delay then grows to a minute
# between attempts, `docker ps` shows the container restarting, and no
# attempt rebuilds anything. A connection failure exits the same way.
check_migrations() {
	local what="$1"
	shift
	log "Checking the ${what} migrations"
	if ! run_migrate "${@:1:5}" "$MIGRATE_QUERY" -path "$6" check; then
		recovery_hint "$what"
		exit 1
	fi
	stop_if_requested
}

# apply_migrations <what> <user> <password> <host> <port> <database>
# <dir>: apply the pending migrations, saying which first. A stop while
# they run lets the running file finish (on_stop), then exits.
apply_migrations() {
	local what="$1" out rc=0
	shift
	out="$(run_migrate "${@:1:5}" "$MIGRATE_QUERY" -path "$6" check)" || rc=$?
	[ -n "$out" ] && printf '%s\n' "$out"
	if [ "$rc" -ne 0 ]; then
		recovery_hint "$what"
		exit 1
	fi
	if [[ "$out" == *"to apply:"* ]]; then
		log "Applying ${what} migrations; do not stop or restart this container until they finish"
	else
		log "Applying ${what} migrations"
	fi
	rc=0
	run_migrate "${@:1:5}" "$MIGRATE_QUERY" -path "$6" up || rc=$?
	if [ "$STOP_REQUESTED" = 1 ]; then
		echo "run.sh: stopped after the running migration; the others are applied at the next start" >&2
		exit 143
	fi
	if [ "$rc" -ne 0 ]; then
		recovery_hint "$what"
		exit "$rc"
	fi
}

# Give the web's read-only user its table-level write grants on logger tables
# (docker/mysql/web-grants.sql). They cannot be given when MySQL initializes
# its data directory, because the tables only exist once the daemon's
# migrations have run, so this follows every `migrate up`. GRANT only adds
# privileges, so a repeat run changes nothing.
#
# It runs as the logger's user, the one the migrations use, which holds
# GRANT OPTION on its own database and ALL on web_grants_version in the
# web's database: docker/mysql/init gives both on a fresh data directory,
# and an older one needs them granted once by hand (web/README.web). The
# image has no mysql client, so the migration runner applies the rendered
# file, recording its version in web_grants_version; resetting that
# version first makes every run apply the file in full. A failure only
# warns: the daemon does not need these grants, only the web's admin
# pages do.
apply_web_grants() {
	if [ -z "${WEB_DB_RO_USER:-}" ] || [ -z "${WEB_DB_APP_NAME:-}" ]; then
		log "Skipping the web table grants (WEB_DB_RO_USER or WEB_DB_APP_NAME is not set)"
		return 0
	fi
	# The names are substituted into SQL and into a sed expression.
	local n
	for n in "$TG_DB_NAME" "$WEB_DB_RO_USER" "$WEB_DB_APP_NAME"; do
		if ! [[ "$n" =~ ^[A-Za-z0-9_]+$ ]]; then
			echo "run.sh: WARNING: not applying the web table grants: '$n' is not a plain name" >&2
			return 0
		fi
	done
	# The host the web's user exists with ('%' or a subnet such as
	# 10.0.88.0/255.255.255.0, env/settings.env.example): an address, a
	# pattern or an address with its netmask, so nothing that quotes or
	# ends the sed expression.
	local host="${TG_DB_CLIENT_HOST:-%}"
	if ! [[ "$host" =~ ^[A-Za-z0-9._%:/-]+$ ]]; then
		echo "run.sh: WARNING: not applying the web table grants: TG_DB_CLIENT_HOST '$host' is not a host" >&2
		return 0
	fi

	log "Applying the web table grants"
	local dir rc=0
	dir="$(mktemp -d)"
	sed -e "s/@TG_DB_NAME@/${TG_DB_NAME}/g" \
		-e "s/@WEB_DB_RO_USER@/${WEB_DB_RO_USER}/g" \
		-e "s|@DB_CLIENT_HOST@|${host}|g" \
		docker/mysql/web-grants.sql >"${dir}/1_web_grants.up.sql"
	local db=("$TG_DB_USER" "$TG_DB_PASSWORD" "$TG_DB_HOST" "$TG_DB_PORT"
		"$WEB_DB_APP_NAME" x-migrations-table=web_grants_version)
	{ run_migrate "${db[@]}" -path "$dir" force -- -1 &&
		run_migrate "${db[@]}" -path "$dir" up; } || rc=$?
	rm -rf "${dir:?}"
	if [ "$rc" -ne 0 ]; then
		echo "run.sh: WARNING: the web table grants were not applied; the web cannot change integrations, routes, bots or the MCP allowlist" >&2
		echo "run.sh: WARNING: a \"command denied\" above most likely means ${TG_DB_USER} lacks GRANT OPTION on ${TG_DB_NAME} or ALL on ${WEB_DB_APP_NAME}.web_grants_version; grant both once as MySQL root (web/README.web, \"Database and accounts\")" >&2
	fi
}

# docker-compose.yml gives each service only the env/ files it needs
# (env/README). Each mode below still unsets the secrets its component does
# not use, before building it, so a variable that reaches the wrong service
# (an env file given to too many, a variable set by hand) is not held by the
# build or by the process run.sh execs either.
# A deployment that holds data sets TG_REQUIRE_EXISTING_DATA=1 (in
# env/settings.env). docker-compose.yml falls back to directories in the
# checkout when a data directory variable is missing from .env, and docker
# creates a missing bind source as an empty directory: the daemon would
# then migrate a fresh database and log into it, TDLib would ask for a new
# login, and the janitor would find every stored file missing. With the
# setting, the daemon refuses to start unless its TDLib session, its file
# store and the logger schema are all there.
require_existing_data() {
	[ "${TG_REQUIRE_EXISTING_DATA:-0}" = 1 ] || return 0
	local missing=() store="${TG_STORAGE_DIR:-./data/storage/files}"
	[ -s "${TG_DATA_DIR:?TG_DATA_DIR is not set}/tdlib/td.binlog" ] ||
		missing+=("TDLib's session (${TG_DATA_DIR}/tdlib/td.binlog)")
	[ -n "$(find "$store" -mindepth 1 -maxdepth 1 -type d -print -quit 2>/dev/null)" ] ||
		missing+=("the file store's contents (${store})")
	run_migrate "$TG_DB_USER" "$TG_DB_PASSWORD" "$TG_DB_HOST" "$TG_DB_PORT" \
		"$TG_DB_NAME" "" -path migrations version >/dev/null 2>&1 ||
		missing+=("the logger schema (no migration version in ${TG_DB_NAME})")
	[ ${#missing[@]} -eq 0 ] && return 0
	echo "run.sh: TG_REQUIRE_EXISTING_DATA is set, but this looks like a fresh deployment:" >&2
	printf 'run.sh:   missing %s\n' "${missing[@]}" >&2
	echo "run.sh: check the data directories in .env (TG_MYSQL_DATA_DIR, TG_TDLIB_DB_DIR, TG_STORE_VOLUME_DIR) and env/settings.env; not starting" >&2
	exit 1
}

case "$MODE" in
daemon)
	: "${TG_DB_HOST:?TG_DB_HOST is not set}" "${TG_DB_PORT:?TG_DB_PORT is not set}"
	: "${TG_DB_USER:?}" "${TG_DB_PASSWORD:?}" "${TG_DB_NAME:?}"
	unset MYSQL_ROOT_PASSWORD MYSQL_PASSWORD WEB_DB_RO_PASSWORD WEB_DB_APP_PASSWORD DISCORD_BOT_TOKEN

	# The migration checks come first, before the slow build: a start
	# that cannot migrate fails within seconds.
	build_dbmigrate
	wait_for_mysql "$TG_DB_HOST" "$TG_DB_PORT"
	require_existing_data
	tg_db=("$TG_DB_USER" "$TG_DB_PASSWORD" "$TG_DB_HOST" "$TG_DB_PORT" "$TG_DB_NAME")
	check_migrations daemon "${tg_db[@]}" migrations

	ensure_submodules submodules/td submodules/mysql-connector-cpp

	log "Building tgloggerd (this compiles TDLib on the first run and is slow)"
	# --target tgloggerd, not everything: build/ also holds discordd, which
	# this container neither runs nor needs, and building it here would
	# make the daemon depend on discordd's own dependencies.
	run_stoppable build_locked build "cmake -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build --target tgloggerd -j${NPROC}"

	apply_migrations daemon "${tg_db[@]}" migrations
	apply_web_grants

	log "Starting tgloggerd"
	exec build/tgloggerd
	;;

web)
	: "${WEB_DB_HOST:?WEB_DB_HOST is not set}" "${WEB_DB_PORT:?WEB_DB_PORT is not set}"
	: "${WEB_DB_APP_USER:?}" "${WEB_DB_APP_PASSWORD:?}" "${WEB_DB_APP_NAME:?}"
	unset MYSQL_ROOT_PASSWORD MYSQL_PASSWORD TG_DB_PASSWORD DISCORD_BOT_TOKEN

	# As in the daemon: the migration checks before the build. web_app
	# owns tgloggerd_web, so it can run the web migrations; at run time
	# it performs only DML.
	build_dbmigrate
	wait_for_mysql "$WEB_DB_HOST" "$WEB_DB_PORT"
	web_db=("$WEB_DB_APP_USER" "$WEB_DB_APP_PASSWORD" "$WEB_DB_HOST" "$WEB_DB_PORT" "$WEB_DB_APP_NAME")
	check_migrations web "${web_db[@]}" web/migrations

	ensure_submodules submodules/drogon submodules/mariadb-connector-c

	log "Building tgloggerd_web (this compiles Drogon on the first run and is slow)"
	prepare_build_dir web/build
	run_stoppable build_cmd "cmake -S web -B web/build -DCMAKE_BUILD_TYPE=Release && cmake --build web/build -j${NPROC}"

	apply_migrations web "${web_db[@]}" web/migrations

	log "Starting tgloggerd_web"
	exec web/build/tgloggerd_web
	;;

discord)
	: "${TG_DB_HOST:?TG_DB_HOST is not set}" "${TG_DB_PORT:?TG_DB_PORT is not set}"
	: "${TG_DB_USER:?}" "${TG_DB_PASSWORD:?}" "${TG_DB_NAME:?}"
	# The Discord bots are rows of discord_bots, not a setting. A
	# DISCORD_BOT_TOKEN still set is read only for the transition, until
	# the bot is imported (web/docs/platform-forwarding.md).
	# discordd mints no /files/ links, so it needs no WEB_APP_KEY.
	unset MYSQL_ROOT_PASSWORD MYSQL_PASSWORD WEB_DB_RO_PASSWORD \
		WEB_DB_APP_PASSWORD WEB_APP_KEY

	# discordd links TDLib (it sends to Telegram as a bot) and the JDBC
	# connector, so it needs the same submodules as the daemon.
	ensure_submodules submodules/td submodules/mysql-connector-cpp

	log "Building discordd (shares build/ with tgloggerd, so TDLib is compiled once)"
	# The configure line must match the daemon's exactly: both containers
	# share build/, and a differing cache would make them reconfigure in a
	# loop against each other.
	build_locked build "cmake -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build --target discordd -j${NPROC}"

	wait_for_mysql "$TG_DB_HOST" "$TG_DB_PORT"
	# The daemon container owns migrations; discordd only reads the schema
	# it produces. Waiting for the table it needs avoids a startup race on
	# a cold deployment where both containers come up together.
	log "Starting discordd"
	exec build/discordd
	;;

webapi)
	# WEB_APP_KEY stays: the service is taking over the web's features, and
	# the web signs its sessions with that key.
	unset MYSQL_ROOT_PASSWORD MYSQL_PASSWORD TG_DB_PASSWORD DISCORD_BOT_TOKEN

	# Only vendor/ is used: GOPROXY=off makes a missing module an error
	# instead of a download. The build cache lives in the bind-mounted
	# webapi/build/, so a restart rebuilds incrementally.
	export GOFLAGS=-mod=vendor GOPROXY=off GOCACHE="${PWD}/webapi/build/cache"

	log "Building webapi"
	build_cmd "cd webapi && go build -o build/webapi ./cmd/webapi"

	# No migrations: the web service owns the web schema and the daemon
	# the logger's. The pools connect lazily, so MySQL need not be up
	# yet; /api/health reports it until it is.
	log "Starting webapi"
	exec webapi/build/webapi
	;;

migrate)
	# A one-off container of the daemon's or the web's service, with that
	# service's environment, while the service itself is stopped
	# (migrations/README, "Recovery"):
	#   docker compose run --rm --no-deps tgloggerd migrate daemon check
	#   docker compose run --rm --no-deps web migrate web force 19
	# Nothing is built but the migration runner; when even that fails to
	# build, the one from an earlier start is used.
	target="${2:-}" cmd="${3:-}"
	case "$target" in
	daemon)
		: "${TG_DB_HOST:?TG_DB_HOST is not set}" "${TG_DB_PORT:?TG_DB_PORT is not set}"
		: "${TG_DB_USER:?}" "${TG_DB_PASSWORD:?}" "${TG_DB_NAME:?}"
		db=("$TG_DB_USER" "$TG_DB_PASSWORD" "$TG_DB_HOST" "$TG_DB_PORT" "$TG_DB_NAME")
		dir=migrations
		unset WEB_DB_APP_PASSWORD
		;;
	web)
		: "${WEB_DB_HOST:?WEB_DB_HOST is not set}" "${WEB_DB_PORT:?WEB_DB_PORT is not set}"
		: "${WEB_DB_APP_USER:?}" "${WEB_DB_APP_PASSWORD:?}" "${WEB_DB_APP_NAME:?}"
		db=("$WEB_DB_APP_USER" "$WEB_DB_APP_PASSWORD" "$WEB_DB_HOST" "$WEB_DB_PORT" "$WEB_DB_APP_NAME")
		dir=web/migrations
		unset TG_DB_PASSWORD
		;;
	*)
		echo "Usage: run.sh migrate <daemon|web> <check|up|force V>" >&2
		exit 2
		;;
	esac
	unset MYSQL_ROOT_PASSWORD MYSQL_PASSWORD WEB_DB_RO_PASSWORD DISCORD_BOT_TOKEN

	if ! build_dbmigrate; then
		[ -x "$DBMIGRATE_BIN" ] || exit 1
		echo "run.sh: WARNING: using the migration runner built before" >&2
	fi
	wait_for_mysql "${db[2]}" "${db[3]}"
	case "$cmd" in
	check)
		run_migrate "${db[@]}" "$MIGRATE_QUERY" -path "$dir" check || {
			rc=$?
			recovery_hint "$target"
			exit "$rc"
		}
		;;
	up)
		apply_migrations "$target" "${db[@]}" "$dir"
		;;
	force)
		v="${4:-}"
		# Only -1 (no version) or a version that has a file here: a
		# version with none is exactly the state that stops the
		# service.
		if ! [[ "$v" =~ ^(-1|[0-9]+)$ ]] || { [ "$v" != -1 ] &&
			! compgen -G "${dir}/$(printf '%06d' "$((10#$v))")_*.up.sql" >/dev/null; }; then
			echo "run.sh: force needs -1 or a version that has a migration in ${dir}/" >&2
			exit 2
		fi
		log "Forcing the ${target} migration version to ${v}"
		run_migrate "${db[@]}" "$MIGRATE_QUERY" -path "$dir" force -- "$v"
		run_migrate "${db[@]}" "$MIGRATE_QUERY" -path "$dir" check || true
		;;
	*)
		echo "Usage: run.sh migrate <daemon|web> <check|up|force V>" >&2
		exit 2
		;;
	esac
	exit 0
	;;

*)
	echo "Usage: run.sh <daemon|web|discord|webapi>" >&2
	echo "       run.sh migrate <daemon|web> <check|up|force V>" >&2
	exit 2
	;;
esac
