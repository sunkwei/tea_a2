// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// util.h -- small cross-platform helpers shared by every module.
//
// Paths and file I/O are implemented directly on top of the platform APIs
// (Win32 wide-character calls on Windows, POSIX calls elsewhere) rather than
// std::filesystem:
//   * every std::string in this program is UTF-8, including paths, which is not
//     what std::filesystem's narrow conversions give you on Windows;
//   * it keeps the code buildable with GCC 6.5, which only has
//     std::experimental::filesystem.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace tea {

// --------------------------------------------------------------------------
// time
// --------------------------------------------------------------------------
std::string now_iso8601();       // UTC, second precision: 2026-01-01T00:00:00Z
std::string now_iso8601_ms();    // UTC, millisecond precision
std::string iso8601_from_unix(int64_t unix_seconds);
/// Parse an ISO-8601 UTC timestamp ("2026-01-01T00:00:00Z" or
/// "...T00:00:00.123Z") into epoch milliseconds. False when the string is
/// not that shape: the caller must then treat the time as unknown, never as
/// zero (1970 would drop every record into the wrong window).
bool iso8601_to_unix_ms(const std::string& s, int64_t* out_ms);
int64_t now_ms();
std::string format_duration_ms(int64_t ms);

/// The local calendar date of a moment, "YYYY-MM-DD", in the machine's own
/// time zone. The journal is filed by the local day: a page belongs to the
/// day it happened, not to the UTC day.
std::string local_date_string(int64_t unix_ms);
/// The local date `days` away from `base_ms` (negative is earlier). The
/// journal is filed by the local day, so "yesterday" means the local
/// yesterday - the day before, not the UTC one.
std::string local_date_offset_days(int64_t base_ms, int days);
/// The local midnight that starts the local day of a moment (and the one
/// that ends it), in epoch ms. `days` moves the day: 0 is the day of
/// `unix_ms`, -1 the day before it. The window of "what happened today" is
/// a local window: the day is the day the person lived through.
int64_t local_day_start_ms(int64_t unix_ms, int days = 0);
int64_t local_day_end_ms(int64_t unix_ms, int days = 0);
/// The local midnight that starts a day ("YYYY-MM-DD") and the one that ends
/// it, in epoch ms. False when the string is not a day. The window is a
/// local one: the day is the day the person lived through.
bool local_day_bounds_ms(const std::string& date, int64_t* start_ms, int64_t* end_ms);
/// The local hour of the day (0-23) of a moment.
int local_hour_of_day(int64_t unix_ms);
/// The local minutes since midnight (0-1439) of a moment.
int local_minutes_of_day(int64_t unix_ms);

// --------------------------------------------------------------------------
// strings
// --------------------------------------------------------------------------
std::string to_lower(std::string s);
std::string trim(const std::string& s);
bool starts_with(const std::string& s, const std::string& prefix);
bool ends_with(const std::string& s, const std::string& suffix);
bool contains(const std::string& s, const std::string& needle);
std::string replace_all(std::string s, const std::string& from, const std::string& to);
std::vector<std::string> split(const std::string& s, char delim);
std::vector<std::string> split_lines(const std::string& s);
std::string join(const std::vector<std::string>& parts, const std::string& sep);

/// Truncate to at most `max_bytes` without splitting a UTF-8 sequence.
std::string truncate_utf8(const std::string& s, size_t max_bytes, bool* truncated = nullptr);

/// The **last** max_bytes of `s` (the tail), cut on a UTF-8 character boundary.
/// The counterpart of truncate_utf8(), which keeps the head.
std::string truncate_utf8_tail(const std::string& s, size_t max_bytes);
/// Drop a trailing incomplete UTF-8 sequence (and, with `head`, a leading one).
/// A file cut in the middle of a multi-byte character would make the whole
/// tool result invalid UTF-8 - and the JSON layer refuses to serialise that,
/// which crashed the agent on a file whose size happened to land mid-character.
void trim_utf8_edges(std::string* s, bool head = false);
size_t utf8_length(const std::string& s);
bool is_valid_utf8(const std::string& s);
/// Replace every byte sequence that is not valid UTF-8 with U+FFFD.
///
/// The world outside is not UTF-8: a binary file, a command that prints raw
/// bytes, a file name in a Latin-1 directory, a GBK-encoded source file. The
/// JSON parser accepts such bytes inside a string, but the serialiser refuses
/// them ("invalid UTF-8 byte at index N"), and that used to kill the whole
/// turn. Sanitising at the source keeps the model request, the session file
/// and the event stream valid UTF-8 instead of merely survivable.
std::string sanitize_utf8(const std::string& s);

/// A size in human units: "63.8 MB" (decimal, what a provider bills) or
/// "63.8 MiB" (binary, what an OS reports).
std::string human_size(uint64_t bytes);
std::string binary_size(uint64_t bytes);

/// The provider's own words when it reports a failure: the "error" field (a
/// string, or an object with a "message"), or a top-level "message"/
/// "detail"/"msg". Always valid UTF-8 - it ends up in an API answer.
std::string json_error_message(const nlohmann::json& j);

/// Show only enough of a secret to identify it: "sk-94e...a84b".
std::string mask_secret(const std::string& secret);

/// An ASCII-only fallback for a `Content-Disposition: attachment` name. The
/// real name travels in `filename*` (RFC 5987); this one exists for old
/// clients and must not contain quotes, separators or control bytes.
std::string ascii_download_name(const std::string& name);

/// Percent-encode for `filename*=UTF-8''...`, so a non-ASCII file name still
/// arrives readable instead of as a row of underscores (RFC 5987/6266).
std::string rfc5987_name(const std::string& name);

/// Normalize a base URL: trimmed, without the trailing '/', and only
/// http:// or https://. Returns "" when the URL cannot be used as a base
/// (empty, or a scheme this build cannot talk to).
std::string normalize_base_url(const std::string& url);

// --------------------------------------------------------------------------
// images
// --------------------------------------------------------------------------
/// Identify an image by its magic bytes rather than by its name: the value ends
/// up in a data: URL the provider parses, and the extension decides how /raw
/// serves it back. Returns nullptr for anything that is not PNG/JPEG/GIF/WebP.
const char* sniff_image_mime(const std::string& bytes);
/// ".png" / ".jpg" / ".gif" / ".webp" for a sniffed MIME type.
std::string image_extension_for(const std::string& mime);
/// The pixel size of an image, read from its header (PNG, GIF, JPEG, WebP).
/// False when the bytes are none of those, or when the header does not
/// carry the size (a truncated file). The pixels are not decoded: only the
/// header is read.
bool image_dimensions(const std::string& bytes, int* width, int* height);

// --------------------------------------------------------------------------
// base64 (used for data: URLs carrying pasted images)
// --------------------------------------------------------------------------
std::string base64_encode(const std::string& bytes);
/// Strict decode: ignores ASCII whitespace and newlines, rejects anything else
/// that is not in the base64 alphabet. Returns false and leaves `out` empty on
/// invalid input, so a malformed data: URL cannot become a truncated image.
bool base64_decode(const std::string& text, std::string* out);

// --------------------------------------------------------------------------
// ids
// --------------------------------------------------------------------------
std::string uuid4();
std::string random_hex(size_t nbytes);
/// A random integer in [lo, hi] (both inclusive). Used for the randomized
/// MQTT heartbeat, so that many devices do not ping the broker in lockstep.
int random_int(int lo, int hi);
std::string make_id(const std::string& prefix);

/// This process's identity on the network: a tea_a2 that drives another one
/// puts it in the `X-A2-Chain` header, and a request that comes back around
/// with this id already in its chain is a loop, not a cascade. Stable for the
/// life of the process, different on every start (and on every machine).
const std::string& a2_instance_id();

// --------------------------------------------------------------------------
// paths -- all strings are UTF-8
// --------------------------------------------------------------------------
std::string home_dir();
std::string tea_home_dir();                 // $HOME/.tea_agent
std::string executable_path();              // absolute path of this binary
std::string executable_dir();               // directory containing this binary
std::string expand_user(const std::string& p);
/// Replace $HOME / ${HOME} / %USERPROFILE% with the home directory.
std::string expand_home_vars(const std::string& p);
std::string path_join(const std::string& a, const std::string& b);
std::string path_filename(const std::string& p);
std::string path_parent(const std::string& p);
std::string path_extension(const std::string& p);   // lower-case, includes the dot
std::string path_stem(const std::string& p);
std::string path_absolute(const std::string& p);    // resolve against the cwd, normalise
std::string path_canonical(const std::string& p);   // path_absolute + symlink resolution
std::string path_generic(const std::string& p);     // backslashes -> forward slashes
bool path_is_absolute(const std::string& p);
bool path_exists(const std::string& p);
bool path_is_dir(const std::string& p);
bool path_is_file(const std::string& p);
bool make_dirs(const std::string& p);
/// Same, but reports *why* it failed: `err` gets the OS reason ("Access is
/// denied"). A bare "cannot create <path>" hides the difference between a
/// missing parent and a directory the process may not write to.
bool make_dirs(const std::string& p, std::string* err);
/// Can the process really write into `dir`? A real write (a probe file that is
/// taken away again), because "readable" and "usable" are different things: a
/// sandboxed or low-integrity process may read a directory and still not be
/// allowed to write there ("Windows error 5: Access is denied").
bool probe_dir_writable(const std::string& dir, std::string* err = nullptr);
bool path_is_within(const std::string& child, const std::string& parent);
uint64_t file_size(const std::string& p);
std::string file_mtime_iso(const std::string& p);

struct DirEntryInfo {
  std::string name;
  std::string path;  // absolute
  bool is_dir = false;
  uint64_t size = 0;
  std::string mtime;  // ISO-8601 UTC
};

/// List one directory level (hidden entries included, "." and ".." excluded).
/// Returns false when the directory cannot be read (err is set).
bool list_directory(const std::string& dir, std::vector<DirEntryInfo>* out, std::string* err);

// --------------------------------------------------------------------------
// files
// --------------------------------------------------------------------------
bool read_file(const std::string& path, std::string* out, size_t max_bytes = 0,
               bool* truncated = nullptr);
/// Read a file as raw bytes. Same as read_file(), but the edges are NOT
/// trimmed to valid UTF-8.
///
/// read_file() drops a trailing byte that looks like the start of a
/// multi-byte character. That is right for text (the JSON layer refuses
/// invalid UTF-8) and fatal for images: a JPEG ends with FF D9, and 0xD9 is
/// the lead byte of a two-byte sequence, so the copy loses its last byte,
/// the provider rejects the picture ("invalid params, 400 (2013)" on
/// MiniMax) and the broken picture stays in the session history - every
/// later request on that session is rejected the same way, so the session is
/// locked for good.
bool read_file_binary(const std::string& path, std::string* out, size_t max_bytes = 0,
                      bool* truncated = nullptr);
/// Read at most the last `max_bytes` of a file (used for log tails).
bool read_file_tail(const std::string& path, size_t max_bytes, std::string* out);
bool write_file(const std::string& path, const std::string& data, bool append = false,
                std::string* err = nullptr);
/// Write `data` to `path` so that a concurrent reader never sees a partial file:
/// the bytes go to `<path>.tmp-<pid>-<n>` next to the target and are renamed over
/// it. Use this for state a running process rewrites (session transcripts, the
/// session index, memory.json, settings.yaml) - a truncate-then-write there can be
/// observed half-written, and a crash in the middle loses the whole file.
bool write_file_atomic(const std::string& path, const std::string& data,
                       std::string* err = nullptr);
/// Overwrite the file from `offset` with `data` and truncate whatever followed.
/// Lets an append-only log refresh its newest line in place (the trajectory
/// writer does exactly that) instead of rewriting the whole file every step.
bool write_file_at(const std::string& path, uint64_t offset, const std::string& data);
bool remove_path(const std::string& path, bool recursive, std::string* err = nullptr);
bool move_path(const std::string& from, const std::string& to, std::string* err = nullptr);

/// Append-only file handle. Uses the platform API so non-ASCII paths work.
class AppendFile {
 public:
  AppendFile() {}
  ~AppendFile();
  AppendFile(const AppendFile&) = delete;
  AppendFile& operator=(const AppendFile&) = delete;
  AppendFile(AppendFile&& other) noexcept;
  AppendFile& operator=(AppendFile&& other) noexcept;

  bool open(const std::string& path, bool truncate = false);
  bool is_open() const { return open_; }
  bool write(const std::string& data);
  /// Write raw bytes. The same as write(const std::string&) but without
  /// making a copy of the chunk first: the upload path writes the socket's
  /// own buffer, several hundred megabytes of it.
  bool write(const char* data, size_t len);
  void close();
  uint64_t size() const;
  const std::string& path() const { return path_; }

 private:
  std::intptr_t handle_ = -1;
  bool open_ = false;
  std::string path_;
  uint64_t base_size_ = 0;  // size when the file was opened
  uint64_t written_ = 0;    // bytes appended by this handle
};

/// A file that is written in pieces and only appears under its final name
/// once the last piece is in.
///
/// The bytes go to `<path>.tmp-<pid>-<n>` next to the target and are renamed
/// over it when the writer is committed, so a reader never sees a half-written
/// file and an interrupted write leaves nothing behind. This is what the web
/// terminal's upload uses: the body can be 300 MB and must not sit in memory.
class AtomicFileWriter {
 public:
  explicit AtomicFileWriter(const std::string& path);
  ~AtomicFileWriter();
  AtomicFileWriter(const AtomicFileWriter&) = delete;
  AtomicFileWriter& operator=(const AtomicFileWriter&) = delete;

  /// Open the temporary file next to the target.
  bool open(std::string* err = nullptr);
  /// Write one piece. False when the write failed.
  bool write(const char* data, size_t len);
  /// Rename the temporary file over the target. False on failure.
  bool commit(std::string* err = nullptr);
  /// Throw the temporary file away; the target keeps its old content.
  void abort();
  /// How many bytes have been written so far.
  uint64_t bytes() const { return written_; }


 private:
  std::string target_;
  std::string temp_;
  AppendFile file_;
  uint64_t written_ = 0;
  bool committed_ = false;
};

// --------------------------------------------------------------------------
// platform / encoding
// --------------------------------------------------------------------------
std::wstring utf8_to_wide(const std::string& s);
std::string wide_to_utf8(const std::wstring& s);
std::string acp_to_utf8(const std::string& s);        // Windows ANSI/OEM page -> UTF-8
std::string native_to_utf8(const std::string& s);     // UTF-8 passthrough, else acp_to_utf8
std::string json_escape(const std::string& s);

/// Serialise JSON without ever throwing on a byte that is not valid UTF-8.
///
/// nlohmann's default is `strict`: one byte that is not valid UTF-8 anywhere
/// in the document aborts the whole serialisation with a type_error. That
/// turned "a file contains one odd byte" into "the agent crashed". `replace`
/// writes U+FFFD instead, so a document that carries text from the outside
/// world can always be serialised.
std::string dump_json(const nlohmann::json& j, int indent = -1);

/// Escape a string so a terminal does not interpret control sequences.
std::string sanitize_for_terminal(const std::string& s);

/// Describe the last OS-level failure: "Windows error 5: Access is denied" on
/// Windows, strerror(errno) elsewhere. Call it immediately after the failing
/// API call.
std::string last_os_error();

// --------------------------------------------------------------------------
// uploads
// --------------------------------------------------------------------------
/// The largest file the web terminals accept, in bytes.
///
/// 100 MB by default. The number lives here, not in the two HTTP layers that
/// enforce it (the agent's `/api/shell/.../upload` and the tunnel terminal's
/// `/api/term/.../upload`), because they are built from separate binaries and
/// two limits that drifted apart would be a bug nobody could see.
///
/// `TEA_AGENT_UPLOAD_MB` lowers (or raises) it per machine: a device with a
/// small disk can say 20, a desktop can say 500. A malformed or out-of-range
/// value is ignored and the default kept - a typo must not make the terminal
/// refuse every file.
std::size_t upload_max_bytes();

/// The same number the way the UI shows it: "100 MB".
std::string upload_max_text();

/// Read a whole number out of a string (a query parameter, a header).
///
/// False when the text is not a number: a piece of an upload says where it
/// belongs, and "abc" is not a place.
bool parse_uint64(const std::string& text, uint64_t* out);

/// The size of one piece of an upload, in bytes.
///
/// The browser sends a file in pieces of this size and the server confirms
/// every piece, so the progress bar shows the far end's truth: how many
/// bytes are really on the disk over there. 1 MB is one round trip per
/// megabyte - fine on a good link, and a piece that gets lost is only lost
/// once.
std::size_t upload_chunk_bytes();

/// The biggest piece the server accepts, in bytes.
///
/// A client may send less than `upload_chunk_bytes()`, but not more: the
/// piece is held in memory while it is written, and this limit keeps that
/// memory bounded.
std::size_t upload_chunk_limit();

/// What the far end really has of one upload.
struct UploadState {
  /// The bytes the far end really stored - not the bytes the browser handed
  /// to its socket, which through a tunnel is nothing like what arrived.
  uint64_t bytes = 0;
  /// The size of the whole file, as the client says it.
  uint64_t total = 0;
  /// The whole file is in and has been renamed to its final name.
  bool committed = false;
  /// Where the file is: its final name once it is committed, the staging
  /// file while it is not.
  std::string path;
};

/// How one piece of an upload ended.
enum class UploadPieceStatus {
  kOk,       ///< the piece is in (or was already there)
  kConflict, ///< the piece does not follow what the far end has
  kInvalid,  ///< the request itself is wrong
  kIoError,  ///< the file system refused
};

/// Take one piece of an upload and say what the far end really has.
///
/// The pieces wait in a staging file next to the target
/// (`.<name>.<upload_id>.part`), so the last step is a rename inside one
/// directory: the file appears under its final name only when it is
/// complete, and a reader never sees half a file.
///
/// `offset` is where this piece starts and `total` the size of the whole
/// file. The pieces must come in order: the server appends each one and
/// answers with the number of bytes it really has, so the client always
/// knows where to continue. A piece that arrives again (its answer got lost
/// on the way) is written over itself, so it lands in the same place.
///
/// `out->bytes` is the number of bytes the far end really has afterwards -
/// that is what a progress bar must be drawn from. On a conflict the answer
/// still carries the far end's own count, so the client can resync and send
/// the missing part.
UploadPieceStatus upload_take_piece(const std::string& target,
                                    const std::string& upload_id,
                                    uint64_t offset, uint64_t total,
                                    const char* data, size_t len,
                                    UploadState* out, std::string* err);

/// Throw the pieces of an upload away (the client gave up).
void upload_cancel(const std::string& target, const std::string& upload_id);

/// Throw away the pieces of earlier uploads of the same file name.
///
/// A browser that goes away half way leaves its pieces behind. They are
/// named after the file they belong to, so the next upload of that name can
/// take the directory back. Only the pieces nobody touched for an hour are
/// thrown away: another upload of the same name may still be running.
void upload_drop_stale_parts(const std::string& dir, const std::string& name,
                              const std::string& keep_id);

}  // namespace tea
