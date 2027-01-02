#include <CrossPointPosition.h>
#include <Epub.h>
#include <FsHelpers.h>
#include <HalStorage.h>
#include <KOReaderCredentialStore.h>
#include <Logging.h>
#include <ProgressComparison.h>
#include <ProgressMapper.h>

#include <algorithm>
#include <memory>
#include <optional>
#include <utility>

#include "RecentBooksStore.h"
#include "SyncEngine.h"
#include "activities/reader/EpubReaderUtils.h"

namespace {
struct SleepBook {
  std::string path;
  CrossPointPosition position;
  KOReaderProgress progress;  // filled by prepareSleepSync()
};
// Lives only between the reader's pre-sleep hook and syncOnSleep().
std::optional<SleepBook> sleepBook;
}  // namespace

KOReaderProgress syncEngine::localProgress(const std::string& documentHash, const std::string& bookPath, Epub* epub,
                                           const CrossPointPosition& position, const SavedProgressPosition& saved) {
  KOReaderProgress progress;
  progress.document = documentHash;
  progress.progress = saved.xpath;
  progress.percentage = saved.percentage;

  // Rich position for server profiles that explicitly support the CrossPoint extension.
  // The HTTP client enforces the same boundary before serializing the extension.
  if (KOREADER_STORE.supportsRichProgress()) {
    KOReaderRichPosition pos;
    const float pct = saved.percentage < 0.0f ? 0.0f : saved.percentage > 1.0f ? 1.0f : saved.percentage;
    pos.pctQ = static_cast<uint32_t>(pct * 1000000.0f + 0.5f);
    pos.spineIndex = static_cast<uint16_t>(position.spineIndex);
    pos.pageNumber = static_cast<uint16_t>(position.pageNumber);
    pos.totalPages = static_cast<uint16_t>(position.totalPages > 0 ? position.totalPages : 1);
    if (position.hasParagraphIndex) {
      pos.paragraphIndex = position.paragraphIndex;
    }
    pos.xpath = saved.xpath;
    progress.position = std::move(pos);
  }

  // Optionally include document metadata (KOReader PR #15306)
  if (KOREADER_STORE.getSendMetadata()) {
    KOReaderMetadata meta;
    const auto lastSlash = bookPath.rfind('/');
    meta.filename = (lastSlash != std::string::npos) ? bookPath.substr(lastSlash + 1) : bookPath;
    if (epub) {
      meta.title = epub->getTitle();
      meta.authors = epub->getAuthor();
      if (KOREADER_STORE.supportsExtendedMetadata()) {
        Epub::SyncMetadata syncMetadata;
        if (epub->loadSyncMetadata(syncMetadata)) {
          meta.isbn = std::move(syncMetadata.isbn);
          meta.asin = std::move(syncMetadata.asin);
          meta.series = std::move(syncMetadata.series);
          meta.seriesIndex = syncMetadata.seriesIndex;
        } else {
          LOG_DBG("SYNC", "Could not read extended EPUB metadata; sending core metadata only");
        }
      }
    } else {
      LOG_ERR("SYNC", "Epub unavailable for metadata; sending filename only");
    }
    // Plugin sidecar fields ("<book>.meta.json", written at download time via
    // the catalog sidecar mechanism or /api/plugin-fs) ride along so a custom
    // sync server can route progress by a service book id.
    // A missing sidecar (the common case) leaves extraJson empty.
    Storage.readFileToString("SYNC", bookPath + ".meta.json", 2 * 1024, meta.extraJson);
    progress.metadata = std::move(meta);
  }
  return progress;
}

void syncEngine::noteSleepBook(const std::string& bookPath, const CrossPointPosition& position) {
  sleepBook = SleepBook{bookPath, position, {}};
}

void syncEngine::sleepBookMoved(const std::string& from, const std::string& to) {
  if (sleepBook && sleepBook->path == from) sleepBook->path = to;
}

bool syncEngine::sleepSyncPending() { return sleepBook.has_value(); }

bool syncEngine::prepareSleepSync() {
  if (!sleepBook) return false;
  // Metadata only, as the manual sync does: no CSS, and no cache rebuild when it is missing.
  auto epub = std::make_shared<Epub>(sleepBook->path, "/.crosspoint");
  epub->setupCacheDir();
  if (!epub->load(false, true)) {
    LOG_ERR("SYNC", "Sync on sleep: could not load the book");
    sleepBook.reset();
    return false;
  }
  sleepBook->progress = localProgress("", sleepBook->path, epub.get(), sleepBook->position,
                                      ProgressMapper::toSavedProgress(epub, sleepBook->position));
  return true;
}

void syncEngine::syncOnSleep() {
  if (!sleepBook) return;
  const SleepBook book = std::move(*sleepBook);
  sleepBook.reset();
  KOReaderProgress progress = book.progress;

  LOG_INF("SYNC", "Sync on sleep: contacting the server");
  const Pull remote = pull(book.path, false);
  if (remote.documentHash.empty() || !remote.extensionsSynced) {
    LOG_ERR("SYNC", "Sync on sleep: stopped before progress");
    return;
  }
  // Never move the server backwards without the user: a further remote position waits for a manual sync.
  const bool upload = remote.result == KOReaderSyncClient::NOT_FOUND ||
                      (remote.result == KOReaderSyncClient::OK && progress.percentage >= remote.remote.percentage);
  if (!upload) {
    LOG_INF("SYNC", "Sync on sleep: progress not uploaded (result=%d remote=%.4f local=%.4f)", remote.result,
            remote.remote.percentage, progress.percentage);
    return;
  }
  progress.document = remote.documentHash;
  const KOReaderSyncClient::Error result = push(progress);
  LOG_INF("SYNC", "Sync on sleep: progress upload result=%d", result);
}

CrossPointPosition syncEngine::mapRemote(const std::shared_ptr<Epub>& epub, const KOReaderProgress& progress,
                                         GfxRenderer& renderer, const int spineHint, const int totalPagesHint) {
  // The standard KOReader progress XPath is the authoritative content anchor.
  // The CrossPoint server's existing rich page hints remain a legacy fallback.
  const SavedProgressPosition koPos = {progress.progress, progress.percentage};
  CrossPointPosition mapped = ProgressMapper::toCrossPoint(epub, koPos, renderer, spineHint, totalPagesHint);
  if (!mapped.hasVisibleTextOffset && progress.position.has_value()) {
    // toCrossPoint above already tried koPos.xpath; if the rich position carries the same XPath,
    // tell fromRichPosition to skip re-resolving it and use its page hints directly.
    const bool sameXPath = progress.position->xpath == progress.progress;
    if (const auto richMapped = ProgressMapper::fromRichPosition(epub, *progress.position, renderer, sameXPath)) {
      mapped = *richMapped;
    }
  }
  return mapped;
}

namespace {
// ponytail: fixed at 3 to bound hashing and requests per wake; make it a setting if people read more in parallel.
constexpr int CHARGING_SYNC_BOOKS = 3;

// Same layout as EpubReaderActivity::onEnter() and loadBookProgress() read; change all three together.
bool readLocalPosition(const Epub& epub, CrossPointPosition& position) {
  HalFile f;
  if (!Storage.openFileForRead("SYNC", epub.getCachePath() + "/progress.bin", f)) return false;
  uint8_t data[10];
  const int size = f.read(data, sizeof(data));
  f.close();
  if (size != 4 && size != 6 && size != 10) return false;
  position = {};
  position.spineIndex = data[0] | (data[1] << 8);
  position.pageNumber = data[2] | (data[3] << 8);
  if (position.pageNumber == UINT16_MAX) position.pageNumber = 0;
  if (size >= 6) position.totalPages = data[4] | (data[5] << 8);
  if (size == 10) {
    position.visibleTextOffset = static_cast<uint32_t>(data[6]) | (static_cast<uint32_t>(data[7]) << 8) |
                                 (static_cast<uint32_t>(data[8]) << 16) | (static_cast<uint32_t>(data[9]) << 24);
    position.hasVisibleTextOffset = true;
  }
  position.hasResolvedSpineIndex = true;
  position.hasMappedPage = position.totalPages > 0;
  return true;
}

void pullBook(const std::string& path, GfxRenderer& renderer) {
  auto epub = std::make_shared<Epub>(path, "/.crosspoint");
  CrossPointPosition local{};
  // A book never opened here, such as one a plugin follow just downloaded, starts at the beginning.
  // An unreadable position file skips the book rather than risk moving it back.
  const bool opened = Storage.exists((epub->getCachePath() + "/progress.bin").c_str());
  if (opened && !readLocalPosition(*epub, local)) return;

  const syncEngine::Pull pull = syncEngine::pull(path, true);
  if (pull.documentHash.empty() || !pull.extensionsSynced || pull.result != KOReaderSyncClient::OK) {
    LOG_INF("SYNC", "Charging sync: %s skipped (result=%d)", path.c_str(), pull.result);
    return;
  }
  // Metadata only, as the manual sync does: no CSS. A book never opened here has no cache yet.
  if (!epub->load(!opened, true) || local.spineIndex >= epub->getSpineItemsCount()) return;

  const float localFraction = local.totalPages > 0 ? static_cast<float>(local.pageNumber) / local.totalPages : 0.0f;
  const float localPercentage = epub->calculateProgress(local.spineIndex, localFraction);
  CrossPointPosition remote = syncEngine::mapRemote(epub, pull.remote, renderer, local.spineIndex, local.totalPages);
  float remotePercentage = pull.remote.percentage;
  if (pull.alternate) {
    const CrossPointPosition alternate =
        syncEngine::mapRemote(epub, *pull.alternate, renderer, local.spineIndex, local.totalPages);
    if (selectRemoteRecord(remote, remotePercentage, alternate, pull.alternate->percentage) ==
        RemoteRecordChoice::Alternate) {
      remote = alternate;
      remotePercentage = pull.alternate->percentage;
    }
  }
  if (compareProgress(local, localPercentage, remote, remotePercentage) != ProgressComparison::RemoteAhead) return;

  std::optional<uint32_t> offset;
  if (remote.hasVisibleTextOffset) offset = remote.visibleTextOffset;
  const bool saved = EpubReaderUtils::saveProgress(*epub, remote.spineIndex, remote.pageNumber, 0, offset);
  LOG_INF("SYNC", "Charging sync: %s moved to %.4f (saved=%d)", path.c_str(), remotePercentage, saved);
}
}  // namespace

void syncEngine::pullRecentBooks(GfxRenderer& renderer, const std::vector<std::string>& alsoPull) {
  if (!KOREADER_STORE.hasCredentials()) return;
  std::vector<std::string> paths;
  for (const RecentBook& book : RECENT_BOOKS.getBooks()) {
    if (paths.size() == CHARGING_SYNC_BOOKS) break;
    if (FsHelpers::hasEpubExtension(book.path) && Storage.exists(book.path.c_str())) paths.push_back(book.path);
  }
  for (const std::string& path : alsoPull) {
    if (FsHelpers::hasEpubExtension(path) && std::find(paths.begin(), paths.end(), path) == paths.end()) {
      paths.push_back(path);
    }
  }
  for (const std::string& path : paths) pullBook(path, renderer);
}
