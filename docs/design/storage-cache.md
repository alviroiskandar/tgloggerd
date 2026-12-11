# Storage cache: a capped file store in front of Telegram

Status: designed 2026-11-18, not implemented. The items that implement
it are in the "Storage" section of [../TODO.md](../TODO.md); the
decisions behind it are under [decisions/](decisions/).

## 1. Problem and goals

The file store (`TG_STORAGE_DIR`, rows in `telegram_files`) has been an
archive: every media file the logger sees is downloaded and kept for
ever. On 2026-11-18 it held 979,136 files, 594 GiB, and grew by 2 to
120 GiB a day, mostly media from channels the account is not even a
member of. 3,812 more rows (1.69 TiB) are over the per-file cap
`TG_MAX_STORE_FILE_SIZE` and kept as metadata only, yet each of them
was downloaded in full to hash it. The disk is shared with other
projects and filled once already (2026-10-22), which crashed MySQL and
TDLib.

The store becomes a cache in front of Telegram:

1. a configurable cap on its total size, evicting the least recently
   accessed files first;
2. a configurable retention (default 90 days): files not accessed for
   that long are evicted;
3. a quick way to fetch a file from Telegram by its id, including
   partial (byte range) fetches of big files;
4. no downloads from chats the account is not a member of: only the
   file id is kept, and the file is fetched from Telegram when someone
   views it.

Eviction removes the bytes, never the row: nine foreign keys reference
`telegram_files` with `ON DELETE SET NULL`, so deleting a row would
silently unlink every message, edit, photo and preview that uses it.
An evicted row keeps `on_disk = 0` and enough to fetch it again.

## 2. Architecture

Only tgloggerd may hold the TDLib session, so it gets a small internal
API that the web calls. The API is a control plane: small JSON
requests and replies. File bytes never travel over it; they move
through the repository mount that every container shares at
`/workspace`.

    browser --GET /files/<token>--> web (MediaController)
      stored and present -> served from the store, as before
      otherwise -> POST tgloggerd /v1/files/{id}/fetch {offset, length}
                   tgloggerd: TDLib downloads that range; replies with
                   where the bytes are on the shared mount
      web serves them with newFileResponse(path, offset, length)
    web --every 60 s--> POST tgloggerd /v1/files/access {ids}
    tgloggerd StorageJanitor: retention and cap sweeps

Why not proxy the bytes: Drogon's HttpClient buffers whole bodies and
has no Unix socket support, and its chunked async stream responses
send no body at all to an HTTP/1.0 upstream request, which is what the
documented nginx configuration sends. Serving from the shared mount
keeps sendfile, Range handling and the existing proxy setup working.

## 3. Schema

Migration 000032 changes `telegram_files`, additively and keeping all
data:

- `tg_unique_id VARCHAR(255) NULL`, UNIQUE: TDLib's `remote.unique_id`,
  which is the same for the same file across sessions and accounts.
  It is the dedup key for files recorded without their bytes.
- `sha256` becomes NULL-able, still UNIQUE. NULL means the bytes have
  never been seen.
- `accessed_at DATETIME NOT NULL DEFAULT CURRENT_TIMESTAMP`, set to
  `created_at` for existing rows (see section 9), with the key
  `idx_files_evict (on_disk, accessed_at)` for the sweeps.
- `alias_of BIGINT UNSIGNED NULL`, a foreign key to
  `telegram_files(id)` ON DELETE SET NULL. When a file fetched on
  demand turns out to have the same bytes as another row, the row
  points at that one instead of taking its sha256; readers follow it
  one hop. This keeps every reference and every minted token valid
  without repointing nine foreign keys.
- The `on_disk` comment changes to say what 0 now means: the bytes are
  not stored (evicted, never fetched, or over the per-file cap) and
  can be fetched from Telegram.

Migration 000052 adds `generated_from_file_id BIGINT UNSIGNED NULL`, a
foreign key to `telegram_files(id)` ON DELETE SET NULL with a key of
its own: the video a generated still was taken from (section 9.1).

## 4. Cross-thread TDLib requests

Only the loop thread may call `send_query`; other threads have nothing
but a fire-and-forget send. The fetch service and the API run on their
own threads and need answers, so `TDLib` gains

    std::future<td_api::object_ptr<td_api::Object>>
    request(td_api::object_ptr<td_api::Function> f);

usable from any thread except the loop thread. The caller registers a
promise in a mutex-guarded map under a fresh id from `aux_query_id_`
(already atomic, seeded at 2^62), then calls `client_manager_->send`
directly. `process_response` looks ids it does not find in `handlers_`
up in that map and fulfils the promise. The reply itself wakes
`receive()`, so nothing else needs waking. Callers wait with a timeout
and remove their entry when it expires; requests fail at once while
the client is not authorized or is closing, and every pending promise
is failed when the loop stops.

## 5. Chat membership

The logger does not know today which chats the account is in. It
caches, per chat id, a member flag:

- from `updateSupergroup` (`supergroup.status`) for supergroups and
  channels, and from a new `updateBasicGroup` handler
  (`basicGroup.status`, `is_active`) for basic groups;
- member: Creator, Administrator, Member, and Restricted with
  `is_member`; not a member: Left, Banned, Restricted without
  `is_member`, and an inactive basic group;
- private chats always count as member, and so does a chat whose
  status has not arrived yet, so that nothing is lost by default.

`is_member_chat(chat_id)` answers on the loop thread, where the
download decisions are made.

## 6. Recording files without downloading them

`maybe_download_message_file`, `maybe_store_link_preview` and
`maybe_download_group_photo` stop downloading when

- the chat is not a member chat and `TG_SKIP_NONMEMBER_MEDIA` is on
  (the default), or
- the file's size is known and at least `TG_MAX_STORE_FILE_SIZE`. This
  ends the download of over-cap files just to hash them.

Such a file is recorded instead: `DB::upsertFileMeta` writes
`tg_file_id`, `tg_unique_id`, type, size and original name with
`on_disk = 0` and `sha256` NULL, upserting on `tg_unique_id`, and the
message is linked to the row exactly as the existing index-hit path
links it. Every normal store records `tg_unique_id` too. User profile
photos are not chat files and are not affected.

## 7. The internal API

- HTTP/1.1 and JSON, in one translation unit
  (`src/tgloggerd/InternalApi.cpp`) on Boost.Beast and Asio, which are
  header-only and already in the build image, with nlohmann-json from
  the system. A small pool of `TG_API_THREADS` threads; request bodies
  are capped at 64 KiB.
- Listens on `TG_API_LISTEN`, empty (off) by default. In the
  deployment it is `0.0.0.0:8091`, which inside the container means
  loopback and the tgnet address 10.0.88.5; nothing is published on
  the host.
- Authentication: `Authorization: Bearer <key>`, where the key is the
  keyed BLAKE2b of the label `tgloggerd:internal-api:v1` under
  `WEB_APP_KEY`, the secret the web and the daemon already share (the
  same construction as the file token subkeys). Compared in constant
  time. No new secret to configure.
- A curated set of operations, never a raw TDLib passthrough: nothing
  the web sends can post a message. Joining a chat (added later for the
  admin join page) takes only an invite link or a public username, which
  the daemon parses itself.

Endpoints (the full contract is [../internal-api.md](../internal-api.md)):

| Endpoint | Does |
|---|---|
| `GET /v1/files/{id}` | Status: on_disk, size, type, ext, alias_of, whether it can be fetched |
| `POST /v1/files/{id}/fetch` | Makes `{offset, length}` local (section 8) and says where the bytes are |
| `POST /v1/files/access` | Records accesses for a batch of ids (section 10) |
| `GET /v1/storage` | Stored bytes, cap, retention, dry-run flag, last sweep |
| `POST /v1/storage/sweep` | Runs a sweep now, optionally as a dry run |

Errors: 400 malformed, 401 bad bearer, 404 unknown file, 410 gone from
Telegram or not accessible to the account, 416 a fetch offset past the
end of the file, 503 busy or not authorized (with `Retry-After`), 504
timed out.

## 8. Fetching on demand

Resolving a row to a TDLib file:

1. `getRemoteFile(tg_file_id)`, then try the download;
2. on a file reference or access error, fetch the row's source again
   and take the file from it: the newest message referencing it
   (`getMessage`, then the same extraction as ingest,
   `message_content_file` or `link_preview_image`), the group photo
   (`getChat`) or the user photo (`getUser`), a photo of the user's or
   group's photo list (by its unique id), the custom emoji whose
   sticker it is (`getCustomEmojiStickers`), the message effect
   holding it (`getMessageEffect`, by its unique id) or the community
   whose photo it is (`getCommunityFullInfo`, by its unique id).
   TDLib's file database is off, so a fresh source is the reliable way
   to a valid reference.

The row-to-TDLib-file mapping is cached in memory.

A generated still (section 9.1) is never resolved: Telegram never had
it, and its message's sources would hand over the message's own
Telegram thumbnail instead. When its blob is not in the store the
fetch is answered 410 `generated` at once (docs/internal-api.md).

Small files (under `TG_MAX_STORE_FILE_SIZE`) are downloaded whole at
priority 32 and handed to the existing `storeDownloadedFile` path,
which hashes and copies them and marks the row stored with
`accessed_at = NOW()`. If the bytes already belong to another row, the
row gets `alias_of` instead and that row's blob is made present. The
reply says `stored` with the id of the row holding the bytes, and the
web serves from the store as usual. With `TG_PRUNE_TDLIB_FILES` on,
TDLib's copy is deleted a minute after storing rather than at once:
ingest may have picked up the same completed download for a message
and still be about to hash it.

Big files are never copied into the store. The service runs
`downloadFile(id, 32, offset, min(length, TG_FETCH_CHUNK), true)`, asks
`getFileDownloadedPrefixSize(offset)`, and replies `partial` with
TDLib's `local.path` and how many bytes from `offset` are there. The
web checks that the path is under TDLib's files directory before
serving it: `TG_TDLIB_FILES_DIR` when set (section 13), else
`/workspace/<TG_DATA_DIR>/tdlib/`.

Limits and housekeeping:

- downloads of the same file are serialized (a second `downloadFile`
  with another range would end the first one's wait);
- at most `TG_FETCH_MAX_ACTIVE` fetches run at once, each bounded by
  `TG_FETCH_TIMEOUT_SECS`;
- a file found gone from Telegram is remembered as such for an hour;
- a partial file is deleted from TDLib's cache (`deleteFile`) once it
  has not been asked for in `TG_FETCH_IDLE_SECS`;
- a file the ingest pipeline is already downloading is waited for, not
  requested again with a conflicting range. Ingest asks for the whole
  file (offset 0, no limit), so a small file's fetch asks the same and
  only raises the priority; a big file's fetch does that too and waits
  for its range to arrive.

## 9. Eviction: the StorageJanitor

A thread of its own, on the pattern of `DiscordForwarder::refresh_loop`,
woken every `TG_STORAGE_SWEEP_SECS` and on request:

1. Retention: rows with `on_disk = 1` and `accessed_at` older than
   `TG_STORAGE_RETENTION_DAYS` (0 turns it off), oldest first, in
   batches of 1000.
2. Cap: if `SUM(file_size)` over `on_disk = 1` exceeds
   `TG_STORAGE_MAX_BYTES` (0 means no cap), the least recently
   accessed rows until the total is at most 95% of the cap.

One eviction is

    UPDATE telegram_files SET on_disk = 0, updated_at = updated_at
     WHERE id = ? AND on_disk = 1 AND accessed_at = ?

and only when that changed exactly one row is the blob unlinked. An
access or a re-store in between moves `accessed_at`, the guard misses
and the file stays. A file seen again is fresh: ingest's upsert sets
`accessed_at = NOW()` when it records or stores a known file, and a
message linked to a known file without a download (an index hit) raises
it to the message's own date (section 10). What remains, a
blob unlinked just after a re-store, heals itself: the web treats a
missing blob as a file to fetch.

`TG_STORAGE_DRY_RUN` makes a sweep report what it would evict (files
and bytes, for retention and for the cap) without changing anything.
It is on unless set to 0: the deployed containers rebuild and migrate
from the checkout whenever they restart, so a janitor that evicted by
default could delete archived bytes before anyone chose to.
Batches are paced to avoid bursts of IO (a second between real
batches). Results are logged and returned by `GET /v1/storage`. The
first sweep runs a minute after start; `TG_STORAGE_SWEEP_SECS=0`
leaves only the sweeps asked for over the API. A sweep stops between
two rows when the daemon shuts down.

Seeding: the migration sets `accessed_at = created_at`. A one-off
script, run as root at the cutover because it reads both schemas,
raises it to the latest real signal of use: the web audit's `media`
rows (authenticated views since July 2026), the newest message that
references the file (a file still being posted is alive) and Discord
media forwards. Retention then evicts only files that are old and
were never seen again.

### 9.1 Generated stills

The videos, animations, video notes and video (.webm) stickers that
have neither a cover nor a Telegram thumbnail get a still taken from
their stored bytes (docs/design/message-types.md section 4.3,
"Generated stills"). A still is a small file of the store like any
other: put in it through the same path as a download (hashed, named by
its digest, under the per-file cap), counted against the total cap,
touched and evicted like the rest. Its row says what it is:
`tg_file_id` `generated:<sha256>`, no `tg_unique_id`, file_type
`thumbnail`, `generated_from_file_id` the video's row.

Since Telegram has no copy, an evicted still is not fetched (section
8): it is taken again from the video. With `TG_GENERATE_STILLS` on,
a real sweep hands the generated stills it evicted (their rows say
`generated:`) to the stills worker once the sweep is over, and the
worker queues the videos each one stands for: the one it was taken
from and the main file of every message it is the thumbnail of. It
takes them before the pass's own backlog, after the new messages. The
message shows its minithumb or type icon meanwhile. A sweep hands on
at most 10000 stills and the worker queues at most as many as it
queues new messages; the rest, like the stills evicted while the
daemon was down or the pass off, wait for the pass at the next start,
for which a message whose thumbnail is an evicted generated still is
a candidate again.

Handing them on after the sweep, not during it, keeps the two from
fighting: a still evicted together with its video gets nothing (a
video whose own bytes are evicted gets no still until they are stored
again), and a still taken again is the most recently accessed row of
the store, so retention leaves it alone for its whole period and the
cap reaches it only after every older file. The same frame of the
same video, taken by the same ffmpeg, gives the same bytes, so the
still usually comes back as the same row (a still with other bytes,
from another ffmpeg, is a new row that takes the evicted one's place
on the messages).

## 10. Access tracking

`accessed_at` is written by the daemon only; the web stays read-only
on `telegram_files`, and no new MySQL grant is needed. The web adds
the id of every file it serves or fetches to a process-wide set and
flushes it every 60 seconds to `POST /v1/files/access`, best effort: a
failed flush never fails a request. The daemon sets
`accessed_at = NOW()`, keeping `updated_at`, for rows whose value is
more than an hour old.

Ingest counts as a use too. When a message, a late link preview or a
profile or group photo is linked to a file already recorded, without a
download, the daemon raises `accessed_at` to the message's date (its
edit date if later; now for a preview or a photo), never past now and
only by more than an hour, keeping `updated_at` (`DB::touchFilesAt`).
The uses are batched on the serial worker (`FileTouches`): each file
keeps its newest date, and they are written as one statement at 1000
files, a minute after the last write, and at stop. Keying the use to
the message's date keeps a backfill of old messages from pinning files
nobody posts any more, while a file that is still being posted stays.

Files are served with `Cache-Control: public, max-age=604800` instead
of a year and `immutable`, so a browser that keeps viewing a file asks
again at least weekly and its views count.

File access times on disk are not used: the store is mounted
`noatime`, so they hold no history; remounting the shared filesystem
would affect other projects; on btrfs an atime update turns every read
into a metadata write; and any reader, hashing or backup alike, would
count as an access.

## 11. The web

`MediaController::serve`:

1. follows `alias_of`;
2. serves a stored file whose blob is present, as before;
3. otherwise asks the daemon to fetch, turning the Range header into
   offset and length: `stored` is served from the store, `partial` as
   a 206 of the bytes available, with the file's full size in
   Content-Range. An open-ended range gets at most one chunk, which
   media players handle by asking for the next;
4. answers 503 with `Retry-After` when the daemon is busy or away, and
   410 when Telegram no longer has the file.

A request with only a token, no session, may fetch small files only;
streaming a big file needs a session (403 otherwise). That bounds what
a leaked token can cost. With `WEB_TGLOGGERD_API` empty nothing is
fetched and an unstored file stays a 404.

Pages stop calling unstored media "too large, not stored". Photos and
stickers render as usual and are fetched when viewed; video, audio and
documents offer "Load from Telegram" (video with `preload="none"`).
The chat JSON gains a `fetchable` flag. `web/docs/media.md` documents
how `/files/<token>` behaves.

## 12. Configuration

| Variable | Default | Deployment |
|---|---|---|
| `TG_API_LISTEN` | empty (off) | `0.0.0.0:8091` |
| `TG_API_THREADS` | 4 | default |
| `TG_STORAGE_MAX_BYTES` | 0 (no cap) | sized to the disk |
| `TG_STORAGE_RETENTION_DAYS` | 90 (0 = off) | 90 |
| `TG_STORAGE_SWEEP_SECS` | 600 (0 = on request only) | default |
| `TG_STORAGE_DRY_RUN` | 1 (report only) | 1 for the first run, then 0 |
| `TG_SKIP_NONMEMBER_MEDIA` | 1 | default |
| `TG_FETCH_MAX_ACTIVE` | 4 | default |
| `TG_FETCH_CHUNK` | 16 MiB | default |
| `TG_FETCH_TIMEOUT_SECS` | 30 | default |
| `TG_FETCH_IDLE_SECS` | 900 | default |
| `TG_TDLIB_FILES_DIR` | empty (`<TG_DATA_DIR>/tdlib`) | on the store's mount (section 13) |
| `TG_GENERATE_STILLS` | 0 (off; `dry` counts) | on once the stills service runs |
| `TG_STILLS_SOCKET` | `/run/tgloggerd-stills/stills.sock` | default |
| `WEB_TGLOGGERD_API` (web) | empty (fetching off) | `http://10.0.88.5:8091` |

Every variable is documented in `env/settings.env.example`
(env/README). The daemon's database pool grows by one connection per
new thread that uses it.

## 13. Writing blobs

### 13.1 Atomic, size-checked publish

A blob is never written in place. `putInStore` hands TDLib's file to
`blob::publish` (src/tgloggerd/BlobPublish.cpp), which:

1. keeps a blob already under the final name when its size is the
   source's, and replaces it otherwise (a blob cut short by an earlier
   crash or a full disk is not adopted);
2. clones the source with `ioctl(FICLONE)` into a temporary file in
   the blob's own directory, `.<name>.tmp.<pid>.<counter>`; where that
   fails with `EXDEV`, `EOPNOTSUPP`, `EINVAL`, `ENOTTY` or `ENOSYS`
   (another mount, no reflinks) it copies the bytes instead;
3. fsyncs the temporary file and checks its size against the
   source's, then renames it onto the final name;
4. fsyncs the blob's directory and the parent of every directory it
   created, so the name survives a crash with its bytes.

Only then is the row written with `on_disk = 1`. On any error the
temporary file is removed and the row is not marked stored. TDLib's
file is never moved: TDLib's file database and the store holds still
use it, and `TG_PRUNE_TDLIB_FILES` deletes it later as before. A clone
gives the blob its own inode sharing TDLib's extents, so keeping
TDLib's copy takes no extra space and pruning it frees none.

Each publish is logged at debug level with how it went (cloned,
copied or skipped, and whether it replaced a blob of another size),
and counted: the counts since start are in every sweep line of the
janitor and in `GET /v1/status` (`store`, docs/internal-api.md), so a
deployment can check that its blobs are clones.

`renameBlob`, which gives a blob its row's extension, follows the same
size rule: the name the row already has is kept only when its size is
the new copy's, and the directory is fsynced after the rename.

Blobs written before this publish existed can still be short or empty.
So where the daemon asks whether a stored file's blob is there (the
fetcher's "stored" answer, and the stills worker's input),
`blob::blobUsable` stands in for a plain existence check: a blob of 0
bytes whose digest is not that of empty content, or one smaller than
its row's `file_size` (when that is known), counts as missing. The
fetcher then downloads the file again and `publish` replaces the bad
blob. The check is "smaller", not "different", because `file_size` is
the size Telegram gave when the row was first written and is never
updated. For an alias, the size compared is the target row's, whose
bytes are the ones served. The web applies the same rule before it
serves a blob from the store.

A temporary file outlives its write only when the daemon dies in the
middle of one. There is no startup sweep for them: finding them means
walking every fan-out directory of the store, millions of them, which
is not cheap at boot, while a leftover is never served (readers open
only final names) and is rare. `scripts/audit_store.py` lists them as
`temp`, apart from bad names; one older than a day is a leftover and
can be deleted:

    find "$TG_STORAGE_DIR" -mindepth 6 -maxdepth 6 -type f \
        -name '.*.tmp.*' -mtime +1 -delete

### 13.2 TDLib's files directory

`TG_TDLIB_FILES_DIR` is TDLib's `files_directory`. Empty, TDLib keeps
its files in its database directory, `<TG_DATA_DIR>/tdlib`. Set, the
daemon creates it (mode 0700) and also sets TDLib's option
`store_all_files_in_files_directory`, without which TDLib keeps
profile photos, stickers, thumbnails, stories and their partial
downloads in the database directory anyway. A relative path is taken
from the working directory, like `TG_DATA_DIR`.

For a stored file to be a clone rather than a copy, TDLib's files
directory and `TG_STORAGE_DIR` must be on ONE mount inside the
container, on a filesystem with reflinks (btrfs, XFS). A clone, like
a rename or a hard link, fails with `EXDEV` across mounts even when
both mounts are the same filesystem; the publish then copies, which is
correct but uses the space twice until TDLib's copy is pruned. In the
compose deployment both are under `/workspace`, one bind mount.

The partial files of big files (section 8) live in this directory, so
everything that checks their paths must use it:

- the daemon's fetcher (FileFetcher) checks against it;
- webapi (`media.TDLibDir`) and the web (`tdlibDir()` in
  web/src/media/Fetch.cpp) read `TG_TDLIB_FILES_DIR` from the shared
  settings, resolved the same way, and fall back to
  `<TG_DATA_DIR>/tdlib` when it is empty. In the compose deployment
  they do not see that directory (only the daemon mounts `/tgdb`, and
  `data/users` is masked in every service), so there the setting must
  be set, outside `data/users`.

TDLib's boot purge (`optimizeStorage`, `TG_PRUNE_TDLIB_ON_START`)
finds the directory itself and needs nothing.

Changing the setting does not move files. TDLib records a file's path
relative to the directory it belongs to and resolves it against the
current one, so it does not look in the old place: a file left there
counts as not downloaded, is downloaded again when needed, and is
never pruned. To change it:

1. stop the daemon;
2. move every directory in `<TG_DATA_DIR>/tdlib` except the database
   files (`db.sqlite*`, `td.binlog`) into the new directory: the file
   type directories (`photos`, `videos`, `documents`, `profile_photos`,
   `stickers`, `thumbnails`, `temp`, ...);
3. set `TG_TDLIB_FILES_DIR` for the daemon, webapi and the web, and
   start them together.
