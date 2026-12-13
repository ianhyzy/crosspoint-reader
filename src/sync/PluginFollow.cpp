#include "PluginFollow.h"

#include <Arduino.h>
#include <ArduinoJson.h>
#include <HalStorage.h>
#include <LibraryBuilder.h>
#include <Logging.h>
#include <MD5Builder.h>

#include "CrossPointState.h"
#include "RecentBooksStore.h"
#include "network/HttpDownloader.h"
#include "network/ProtectedPaths.h"
#include "util/BookCacheUtils.h"
#include "util/PluginEvents.h"
#include "util/PluginHttp.h"
#include "util/PluginLocations.h"
#include "util/StringUtils.h"
#include "util/UrlUtils.h"

namespace pluginfollow {
namespace {

using pluginhttp::Headers;
using pluginhttp::substituteAll;

constexpr size_t MAX_MANIFEST_SIZE = 8 * 1024;       // the catalog's manifest cap
constexpr size_t MAX_RESPONSE = 16 * 1024;           // a one-item list
constexpr size_t MAX_URL_ANSWER = 48 * 1024;         // the catalog's cap for the same url_path request
constexpr uint32_t MAX_DOWNLOAD_MS = 3 * 60 * 1000;  // a stalled server cannot hold the wake
// Which plugin list to follow; outside the plugin folder, so a plugin update keeps it.
constexpr char SETTINGS_FILE[] = "/.crosspoint/follow.json";
// The "since" value of the book followed last.
constexpr char STATE_FILE[] = "/.crosspoint/follow_since.txt";

struct Item {
  std::string id, title, author, url;
};

// The catalog's template variables that a background request can know.
struct Context {
  Headers config;
  std::string token;
  Item item;

  std::string sub(std::string tpl) const {
    substituteAll(tpl, "{token}", token);
    for (const auto& kv : config) substituteAll(tpl, ("{cfg." + kv.first + "}").c_str(), kv.second);
    const std::pair<const char*, const std::string*> fields[] = {
        {"id", &item.id}, {"title", &item.title}, {"author", &item.author}, {"url", &item.url}};
    for (const auto& [name, value] : fields) {
      substituteAll(tpl, ("{" + std::string(name) + "}").c_str(), *value);
      substituteAll(tpl, ("{" + std::string(name) + "_enc}").c_str(), pluginhttp::urlEncodeQuery(*value));
    }
    return tpl;
  }

  Headers sub(const Headers& headers) const {
    Headers out;
    out.reserve(headers.size());
    for (const auto& h : headers) out.emplace_back(h.first, sub(h.second));
    return out;
  }
};

std::string md5Hex(const std::string& text) {
  MD5Builder md5;
  md5.begin();
  md5.add(reinterpret_cast<const uint8_t*>(text.data()), text.size());
  md5.calculate();
  return md5.toString().c_str();
}

// Where the catalog saves this item; empty when the manifest's paths are refused.
// Mirrors PluginCatalogActivity::downloadDir() and the path checks in downloadBook().
std::string destPath(const std::string& pluginDir, JsonVariantConst dl, const Context& ctx) {
  std::string dir = pluginhttp::inPluginDir(pluginDir, dl["dest_dir"] | "");
  if (!dir.empty() && !protectedpaths::isPluginPath(dir)) return "";
  for (const auto& kv : ctx.config) {
    if (kv.first != "dest_dir" || kv.second.empty()) continue;
    std::string custom = kv.second.front() == '/' ? kv.second : "/" + kv.second;
    while (custom.size() > 1 && custom.back() == '/') custom.pop_back();
    if (custom == "/") {
      dir.clear();
    } else if (protectedpaths::isPluginPath(custom)) {
      dir = custom;
    } else {
      LOG_ERR("FLW", "config dest_dir rejected: %s", kv.second.c_str());
    }
    break;
  }
  if (!dir.empty() && !Storage.exists(dir.c_str()) && !Storage.mkdir(dir.c_str())) dir.clear();  // SD root

  const std::string name = StringUtils::sanitizeFilenamePreservingExtension(ctx.sub(dl["filename"] | "{title}.epub"));
  if (name.empty() || name.find("..") != std::string::npos || name.find('/') != std::string::npos) return "";
  const std::string dest = dir + "/" + name;
  return protectedpaths::isPluginPath(dest) ? dest : "";
}

void writeSidecar(JsonVariantConst sidecar, const Context& ctx, const std::string& dest) {
  std::string path = sidecar["path"] | "";
  std::string body = sidecar["body"] | "";
  if (path.empty() || body.empty()) return;
  const std::string md5 = md5Hex(dest);
  path = ctx.sub(path);
  body = ctx.sub(body);
  for (std::string* s : {&path, &body}) {
    substituteAll(*s, "{md5}", md5);
    substituteAll(*s, "{dest}", dest);
  }
  if (!protectedpaths::isPluginPath(path) || !Storage.writeFile(path.c_str(), String(body.c_str()))) {
    LOG_ERR("FLW", "Sidecar not written: %s", path.c_str());
  }
}

// pluginhttp::resolvePath plus one "list[key=value]" step: the first element of
// list whose key is value, e.g. "files[format=epub].downloadUrl".
JsonVariantConst resolveMatch(JsonVariantConst root, const std::string& path) {
  const size_t open = path.find('[');
  const size_t eq = path.find('=', open);
  const size_t close = path.find(']', open);
  if (open == std::string::npos || eq == std::string::npos || close == std::string::npos || eq > close) {
    return pluginhttp::resolvePath(root, path);
  }
  const std::string key = path.substr(open + 1, eq - open - 1);
  const std::string value = path.substr(eq + 1, close - eq - 1);
  const std::string rest = close + 2 <= path.size() ? path.substr(close + 2) : "";
  for (JsonVariantConst item : pluginhttp::resolvePath(root, path.substr(0, open)).as<JsonArrayConst>()) {
    if (pluginhttp::variantToString(item[key.c_str()]) == value) return pluginhttp::resolvePath(item, rest);
  }
  return JsonVariantConst();
}

// The catalog's download without its UI. ponytail: no password-grant token
// refresh and no backoff; a failed download is retried from the start on every wake.
bool download(const std::string& pluginName, JsonVariantConst dl, JsonVariantConst follow, const Context& ctx,
              const std::string& dest) {
  pluginhttp::RequestSpec req;
  pluginhttp::readRequest(dl, "GET", req);
  const std::string requestUrl = ctx.sub(req.url);
  const Headers headers = ctx.sub(req.headers);
  // follow.json may pick the file itself: a book's first file is not always an EPUB.
  const std::string urlPath = follow["url_path"] | (dl["url_path"] | "");
  std::string fileUrl = requestUrl;
  bool sendHeaders = urlPath.empty();
  if (!urlPath.empty()) {
    String response;
    const int status =
        pluginhttp::request(nullptr, requestUrl, req.method, ctx.sub(req.body), headers, response, MAX_URL_ANSWER);
    JsonDocument answer;
    if (status < 200 || status >= 300 || deserializeJson(answer, response) != DeserializationError::Ok) {
      LOG_ERR("FLW", "Download request failed: HTTP %d", status);
      return false;
    }
    fileUrl = pluginhttp::variantToString(resolveMatch(answer.as<JsonVariantConst>(), urlPath));
    sendHeaders = UrlUtils::resolveServerPath(fileUrl, requestUrl);
  }
  if (fileUrl.empty()) return false;

  bool cancel = false;
  const uint32_t start = millis();
  const auto deadline = [&cancel, start](size_t, size_t) { cancel = cancel || millis() - start > MAX_DOWNLOAD_MS; };
  const auto result = HttpDownloader::downloadToFile(pluginhttp::escapeUrl(fileUrl), dest, deadline, &cancel,
                                                     ctx.sub(dl["username"] | ""), ctx.sub(dl["password"] | ""),
                                                     sendHeaders ? headers : Headers{});
  if (result != HttpDownloader::OK) {
    LOG_ERR("FLW", "Download failed (%d): %s", static_cast<int>(result), dest.c_str());
    return false;
  }
  clearBookCache(dest);
  if (library::isLibraryBookFile(dest)) library::markLibraryIndexDirty();
  writeSidecar(dl["sidecar"], ctx, dest);
  // Queued like a catalog download; delivered at the next drain.
  if (pluginevents::anySubscriber(pluginevents::Event::BookDownloaded)) {
    const pluginevents::Var vars[] = {
        {"path", dest.c_str()}, {"title", ctx.item.title.c_str()}, {"plugin", pluginName.c_str()}};
    pluginevents::emit(pluginevents::Event::BookDownloaded, vars, 3);
  }
  return true;
}

bool followPlugin(const std::string& pluginName, const std::string& pluginDir, JsonVariantConst follow,
                  const JsonDocument& doc) {
  Context ctx;
  pluginhttp::loadConfigFile(pluginhttp::inPluginDir(pluginDir, doc["config"]["file"] | ""), ctx.config);
  pluginhttp::loadTokenFromFile(pluginhttp::inPluginDir(pluginDir, doc["token"]["file"] | ""),
                                doc["token"]["path"] | "token", ctx.token);

  JsonVariantConst browse = doc["browse"];
  Headers headers;
  pluginhttp::readHeaders(browse["headers"], headers);
  JsonDocument list;
  {
    String response;
    const int status =
        pluginhttp::request(nullptr, ctx.sub(follow["url"] | ""), "GET", "", ctx.sub(headers), response, MAX_RESPONSE);
    if (status < 200 || status >= 300 || deserializeJson(list, response) != DeserializationError::Ok) {
      LOG_ERR("FLW", "Reading list failed: HTTP %d", status);
      return false;
    }
  }
  const JsonVariantConst first = pluginhttp::resolvePath(list.as<JsonVariantConst>(), browse["items"] | "")[0];
  JsonVariantConst fields = browse["fields"];
  const auto field = [&first](const char* path) {
    return path[0] ? pluginhttp::variantToString(pluginhttp::resolvePath(first, path)) : std::string();
  };
  ctx.item = {field(fields["id"] | ""), field(fields["title"] | "title"), field(fields["author"] | ""),
              field(fields["url"] | "")};
  const std::string since = field(follow["since"] | "");
  if (ctx.item.title.empty() || since.empty()) return false;  // nothing in progress

  // No state file yet: the first wake follows the list.
  std::string followed;
  if (Storage.exists(STATE_FILE)) Storage.readFileToString("FLW", STATE_FILE, 64, followed);
  // Fixed-width UTC times (ISO 8601) compare as text.
  if (since <= followed) return false;

  JsonVariantConst dl = doc["download"];
  const std::string dest = destPath(pluginDir, dl, ctx);
  if (dest.empty()) {
    LOG_ERR("FLW", "Refused download path for %s", ctx.item.title.c_str());
    return false;
  }
  if (!Storage.exists(dest.c_str()) && !download(pluginName, dl, follow, ctx, dest)) return false;
  Storage.writeFile(STATE_FILE, String(since.c_str()));
  if (APP_STATE.openEpubPath == dest) return false;

  LOG_INF("FLW", "Opening %s", dest.c_str());
  APP_STATE.openEpubPath = dest;
  APP_STATE.lastSleepFromReader = true;  // wake into the book
  APP_STATE.saveToFile();
  std::string cover;  // keep the thumbnail of a book opened before
  for (const auto& book : RECENT_BOOKS.getBooks()) {
    if (book.path == dest) cover = book.coverBmpPath;
  }
  RECENT_BOOKS.addBook(dest, ctx.item.title, ctx.item.author, cover);
  return true;
}

}  // namespace

bool follow() {
  std::string raw;
  JsonDocument settings;
  if (!Storage.exists(SETTINGS_FILE) || !Storage.readFileToString("FLW", SETTINGS_FILE, 2048, raw)) return false;
  if (deserializeJson(settings, raw) != DeserializationError::Ok || !settings["url"].is<const char*>()) {
    LOG_ERR("FLW", "Unreadable %s", SETTINGS_FILE);
    return false;
  }
  const std::string name = settings["plugin"] | "";
  const bool validName = !name.empty() && name.find('/') == std::string::npos && name != "..";
  const std::string dir = validName ? PluginLocations::findPluginDir(name.c_str()) : "";
  JsonDocument doc;
  if (dir.empty() || !Storage.readFileToString("FLW", dir + "/device.json", MAX_MANIFEST_SIZE, raw) ||
      deserializeJson(doc, raw) != DeserializationError::Ok) {
    LOG_ERR("FLW", "Plugin not installed: %s", name.c_str());
    return false;
  }
  return followPlugin(name, dir, settings.as<JsonVariantConst>(), doc);
}

}  // namespace pluginfollow
