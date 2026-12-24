#include "firmware.h"
#include "file_ops.h"

#include <switch.h>
#include <curl/curl.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#ifndef VITA3K_NX_VERSION
#error "VITA3K_NX_VERSION must come from switch-launcher/version.mk"
#endif

static const char *FW_INSTALL_DIR = "sdmc:/switch/vita3k/install/";
static const char *FW_VITA_DIR    = "sdmc:/switch/vita3k/vita";

// (the installer takes every .PUP file of install/)
const char *const FIRMWARE_PUP_NAMES[3] = {
  "PSP2UPDAT_preinst.PUP", "PSVUPDAT.PUP", "PSP2UPDAT_font.PUP"
};

static constexpr std::uint64_t MIN_PUP_BYTES = 1ULL * 1024 * 1024;
static constexpr std::uint64_t MAX_PUP_BYTES = 512ULL * 1024 * 1024;

struct PupFile {
  const char *url;
  std::uint64_t size;
  const char *sha256;
};
static const PupFile PUP_FILES[3] = {
  {"http://dus01.psp2.update.playstation.net/update/psp2/image/2022_0209/pre_efd1ef6c1cc2fe92e72e9e783e421237/PSP2UPDAT.PUP?dest=us",
   128798720, "339d1439eb329cfbd1a936f0a1563458e0555ef52975486b2844e24b6049e33e"},
  {"http://dus01.psv.update.playstation.net/update/psv/image/2022_0209/rel_f2c7b12fe85496ec88a0391b514d6e3b/PSVUPDAT.PUP",
   133834240, "6ef6dc8da6db026f28647713e473486d770087a605c52a8d751bfca7478386cf"},
  {"http://dus01.psp2.update.playstation.net/update/psp2/image/2022_0209/sd_59dcf059d3328fb67be7e51f8aa33418/PSP2UPDAT.PUP?dest=us",
   56778752, "c3c03fc7363dd573d90e5157629bf11551f434b283cc898d9ffc71dd716b791c"},
};

static bool hasFiles(const std::string &folder, const std::string &ending) {
  std::vector<FolderEntry> entries;
  ListFolder(folder, entries);
  return std::any_of(entries.begin(), entries.end(), [&](const FolderEntry &entry) {
    return entry.file && entry.name[0] != '.' && entry.name.size() >= ending.size() &&
           !strcasecmp(entry.name.c_str() + entry.name.size() - ending.size(), ending.c_str());
  });
}

bool firmware_is_installed() {
  return hasFiles(std::string(FW_VITA_DIR) + "/sa0/data/font/pvf", "") &&
         hasFiles(std::string(FW_VITA_DIR) + "/vs0/sys/external", ".suprx");
}

// (any official version can be installed from a file)
static bool looksLikePup(const std::string &path) {
  FILE *file = fopen(path.c_str(), "rb");
  if (!file) return false;
  struct stat info{};
  char magic[5]{};
  const bool pup = fstat(fileno(file), &info) == 0 && static_cast<std::uint64_t>(info.st_size) >= MIN_PUP_BYTES &&
                   static_cast<std::uint64_t>(info.st_size) <= MAX_PUP_BYTES &&
                   fread(magic, 1, sizeof(magic), file) == sizeof(magic) && !memcmp(magic, "SCEUF", 5);
  fclose(file);
  return pup;
}

bool firmware_local_files_present(std::vector<std::string> *missing) {
  missing->clear();
  for (const char *name : FIRMWARE_PUP_NAMES)
    if (!looksLikePup(std::string(FW_INSTALL_DIR) + name)) missing->push_back(name);
  return missing->empty();
}

// When the console's DNS blocks Sony's update hosts (90DNS, Pi-hole...), they are resolved by public DNS. The size and
// the hash of the files are known.
static std::string firmware_url_host(const std::string &url) {
  size_t start = url.find("://");
  start = start == std::string::npos ? 0 : start + 3;
  const size_t end = url.find_first_of(":/?", start);
  return url.substr(start, end == std::string::npos ? std::string::npos : end - start);
}

static std::string ipv4_text(std::uint32_t address) {
  char text[16];
  snprintf(text, sizeof(text), "%u.%u.%u.%u", address >> 24, (address >> 16) & 255, (address >> 8) & 255,
           address & 255);
  return text;
}

// Skips a (possibly compressed) DNS name; returns the offset after it, or 0 when malformed.
static size_t dns_skip_name(const std::uint8_t *packet, size_t size, size_t at) {
  while (at < size) {
    const std::uint8_t length = packet[at];
    if (length == 0) return at + 1;
    if ((length & 0xC0) == 0xC0) return at + 2 <= size ? at + 2 : 0;
    at += 1u + length;
  }
  return 0;
}

// One A query to `server` (dotted IPv4) on UDP port 53, 3 s timeout. The first usable IPv4 answer, or 0.
static std::uint32_t dns_query_a(const char *server, const std::string &host) {
  std::uint8_t query[512];
  size_t n = 0;
  const std::uint16_t id = static_cast<std::uint16_t>(armGetSystemTick());
  const std::uint8_t header[12] = {static_cast<std::uint8_t>(id >> 8), static_cast<std::uint8_t>(id), 0x01, 0x00,
                                   0, 1, 0, 0, 0, 0, 0, 0}; // recursion desired, one question
  memcpy(query, header, sizeof(header));
  n = sizeof(header);
  for (size_t start = 0; start < host.size();) {
    size_t dot = host.find('.', start);
    if (dot == std::string::npos) dot = host.size();
    const size_t length = dot - start;
    if (!length || length > 63 || n + length + 6 > sizeof(query)) return 0;
    query[n++] = static_cast<std::uint8_t>(length);
    memcpy(query + n, host.data() + start, length);
    n += length;
    start = dot + 1;
  }
  const std::uint8_t tail[5] = {0, 0, 1, 0, 1}; // root, type A, class IN
  memcpy(query + n, tail, sizeof(tail));
  n += sizeof(tail);

  const int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (s < 0) return 0;
  struct timeval timeout{};
  timeout.tv_sec = 3;
  setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
  struct sockaddr_in to{};
  to.sin_family = AF_INET;
  to.sin_port = htons(53);
  std::uint32_t found = 0;
  if (inet_pton(AF_INET, server, &to.sin_addr) == 1 &&
      sendto(s, query, n, 0, reinterpret_cast<struct sockaddr *>(&to), sizeof(to)) == static_cast<ssize_t>(n)) {
    std::uint8_t reply[1024];
    const ssize_t got = recv(s, reply, sizeof(reply), 0);
    if (got >= 12 && reply[0] == query[0] && reply[1] == query[1] && (reply[2] & 0x80) && (reply[3] & 0x0F) == 0) {
      const size_t size = static_cast<size_t>(got);
      const unsigned questions = (reply[4] << 8) | reply[5];
      const unsigned answers = (reply[6] << 8) | reply[7];
      size_t at = 12;
      for (unsigned i = 0; i < questions && at; i++) {
        at = dns_skip_name(reply, size, at);
        at = at && at + 4 <= size ? at + 4 : 0;
      }
      for (unsigned i = 0; i < answers && at && !found; i++) {
        at = dns_skip_name(reply, size, at);
        if (!at || at + 10 > size) break;
        const unsigned type = (reply[at] << 8) | reply[at + 1];
        const unsigned klass = (reply[at + 2] << 8) | reply[at + 3];
        const unsigned length = (reply[at + 8] << 8) | reply[at + 9];
        at += 10;
        if (at + length > size) break;
        if (type == 1 && klass == 1 && length == 4)
          found = (std::uint32_t(reply[at]) << 24) | (std::uint32_t(reply[at + 1]) << 16) |
                  (std::uint32_t(reply[at + 2]) << 8) | reply[at + 3];
        at += length;
      }
    }
  }
  close(s);
  // (an answer in 127/8 or 0.0.0.0 is a block too)
  return found && (found >> 24) != 127 ? found : 0;
}

// "host:80:address" for CURLOPT_RESOLVE when the console's DNS blocks the host (no answer, or only loopback or
// null addresses), else empty.
static std::string firmware_dns_bypass(const std::string &url) {
  const std::string host = firmware_url_host(url);
  if (host.empty()) return {};
  struct addrinfo hints{};
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  struct addrinfo *result = nullptr;
  const int error = getaddrinfo(host.c_str(), nullptr, &hints, &result);
  bool blocked = true;
  for (const struct addrinfo *entry = error ? nullptr : result; entry; entry = entry->ai_next) {
    if (!entry->ai_addr) continue;
    const std::uint32_t address =
        ntohl(reinterpret_cast<const struct sockaddr_in *>(entry->ai_addr)->sin_addr.s_addr);
    if (address != 0 && (address >> 24) != 127) blocked = false;
  }
  if (result) freeaddrinfo(result);
  if (!blocked) return {};
  static const char *const kResolvers[] = {"1.1.1.1", "8.8.8.8"};
  for (const char *resolver : kResolvers) {
    const std::uint32_t answer = dns_query_a(resolver, host);
    if (answer) return host + ":80:" + ipv4_text(answer);
  }
  return {};
}

struct PupDownload {
  FILE *file;
  std::uint64_t size;
  FirmwareProgress &progress;
  std::uint64_t written = 0;   // and hashed
  Sha256Context hash{};
  bool failed = false;   // to be written, or more than there should be

  void Restart() {
    fseek(file, 0, SEEK_SET);
    sha256ContextCreate(&hash);
    progress.done = written = 0;
  }
  void Hash(const void *data, size_t bytes) {
    sha256ContextUpdate(&hash, data, bytes);
    progress.done = written += bytes;
  }
};

static size_t write_pup(void *data, size_t size, size_t count, void *user) {
  PupDownload &download = *static_cast<PupDownload *>(user);
  const size_t bytes = size * count;
  if (bytes > download.size - download.written || fwrite(data, 1, bytes, download.file) != bytes) {
    download.failed = true;
    return 0;
  }
  download.Hash(data, bytes);
  return bytes;
}

static int pup_progress(void *user, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
  return static_cast<FirmwareProgress *>(user)->cancel ? 1 : 0;
}

enum class Attempt { Complete, Interrupted, Failed };

// One attempt to get the rest of the file.
static Attempt fetchRest(const char *url, PupDownload &download) {
  CURL *c = curl_easy_init();
  if (!c) return Attempt::Failed;
  struct curl_slist *resolve = nullptr;
  const std::string bypass = firmware_dns_bypass(url);
  if (!bypass.empty()) {
    resolve = curl_slist_append(nullptr, bypass.c_str());
    curl_easy_setopt(c, CURLOPT_RESOLVE, resolve);
  }
  curl_easy_setopt(c, CURLOPT_URL, url);
  curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, write_pup);
  curl_easy_setopt(c, CURLOPT_WRITEDATA, &download);
  curl_easy_setopt(c, CURLOPT_BUFFERSIZE, 128L * 1024);
  curl_easy_setopt(c, CURLOPT_RESUME_FROM_LARGE, static_cast<curl_off_t>(download.written));
  // (Sony's certificates don't fit these old host names)
  curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 0L);
#if LIBCURL_VERSION_NUM >= 0x075500
  curl_easy_setopt(c, CURLOPT_PROTOCOLS_STR, "http");
#else
  curl_easy_setopt(c, CURLOPT_PROTOCOLS, CURLPROTO_HTTP);
#endif
  curl_easy_setopt(c, CURLOPT_FAILONERROR, 1L);
  curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
  curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, pup_progress);
  curl_easy_setopt(c, CURLOPT_XFERINFODATA, &download.progress);
  curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 30L);
  curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 1024L);
  curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 20L);
  curl_easy_setopt(c, CURLOPT_USERAGENT, "Vita3K-nx/" VITA3K_NX_VERSION);
  const CURLcode result = curl_easy_perform(c);
  long code = 0;
  curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
  curl_easy_cleanup(c);
  curl_slist_free_all(resolve);

  if (result == CURLE_OK && !download.failed && download.written == download.size) return Attempt::Complete;
  if (download.failed || download.progress.cancel) return Attempt::Failed;
  if (result == CURLE_RANGE_ERROR || code == 416) {
    // (the server only gives the whole file)
    download.Restart();
    return Attempt::Interrupted;
  }
  return result == CURLE_HTTP_RETURNED_ERROR && code < 500 ? Attempt::Failed : Attempt::Interrupted;
}

static bool hashMatches(PupDownload &download, const char *sha256) {
  std::array<u8, SHA256_HASH_SIZE> hash{};
  sha256ContextGetHash(&download.hash, hash.data());
  char text[SHA256_HASH_SIZE * 2 + 1];
  for (size_t index = 0; index < hash.size(); ++index) snprintf(text + index * 2, 3, "%02x", hash[index]);
  return !strcmp(text, sha256);
}

// Reads what the file has already. False when it is not the beginning of the wanted one, or it was cancelled.
static bool hashExisting(PupDownload &download) {
  std::vector<char> piece(1024 * 1024);
  while (!download.progress.cancel) {
    const size_t count = fread(piece.data(), 1, piece.size(), download.file);
    if (!count) return !ferror(download.file);
    if (count > download.size - download.written) return false;
    download.Hash(piece.data(), count);
  }
  return false;
}

static bool complete(const std::string &path, const PupFile &pup, FirmwareProgress &progress) {
  struct stat info{};
  if (stat(path.c_str(), &info) != 0 || static_cast<std::uint64_t>(info.st_size) != pup.size) return false;
  FILE *file = fopen(path.c_str(), "rb");
  if (!file) return false;
  setvbuf(file, nullptr, _IONBF, 0);
  PupDownload existing{file, pup.size, progress};
  existing.Restart();
  const bool whole = hashExisting(existing) && existing.written == pup.size && hashMatches(existing, pup.sha256);
  fclose(file);
  return whole;
}

const char *firmware_download(FirmwareProgress &progress) {
  constexpr int MAXIMUM_ATTEMPTS = 8;   // in a row that bring nothing
  static const char *const failures[3] = {"Could not download the pre-install firmware.", "Could not download the system firmware.",
                                          "Could not download the firmware system data."};
  for (int index = 0; index < 3; ++index) {
    const PupFile &pup = PUP_FILES[index];
    const std::string path = std::string(FW_INSTALL_DIR) + FIRMWARE_PUP_NAMES[index], partial = path + ".part";
    progress.done = 0;
    progress.total = pup.size;
    progress.file = index;
    if (complete(path, pup, progress)) continue;

    FILE *file = fopen(partial.c_str(), "r+b");
    if (!file) file = fopen(partial.c_str(), "w+b");
    if (!file) return "The destination could not be written. Check its free space.";
    setvbuf(file, nullptr, _IOFBF, 1024 * 1024);
    PupDownload download{file, pup.size, progress};
    download.Restart();
    if (!hashExisting(download)) download.Restart();
    fseek(file, 0, SEEK_CUR);   // (between reading and writing)
    Attempt attempt = download.written == pup.size ? Attempt::Complete : Attempt::Interrupted;
    for (int inVain = 0; attempt == Attempt::Interrupted && inVain < MAXIMUM_ATTEMPTS && !progress.cancel;) {
      const std::uint64_t before = download.written;
      attempt = fetchRest(pup.url, download);
      inVain = download.written > before ? 1 : inVain + 1;
      for (int tenths = attempt == Attempt::Interrupted ? inVain * 10 : 0; tenths > 0 && !progress.cancel; --tenths)
        svcSleepThread(100'000'000);
    }
    const bool saved = fflush(file) == 0 && fsync(fileno(file)) == 0 && !download.failed;
    fclose(file);
    const bool whole = attempt == Attempt::Complete && saved && hashMatches(download, pup.sha256);
    if (whole && RenameOver(partial, path)) continue;
    // (what an interrupted download has is kept for the next try)
    if (attempt != Attempt::Interrupted || progress.cancel) remove(partial.c_str());
    return saved && !whole ? failures[index] : "The destination could not be written. Check its free space.";
  }
  return nullptr;
}
