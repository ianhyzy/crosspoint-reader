#pragma once
#include <string>
#include <vector>

// Follows a plugin's reading list named in /.crosspoint/follow.json. The list's
// first three books are downloaded when missing. With "open": true, the first
// becomes the open book when it was read after the one followed last. Needs WiFi.
namespace pluginfollow {
struct Result {
  bool opened = false;             // the open book changed
  std::vector<std::string> books;  // the list's books that are on the SD card
};
Result follow();
}  // namespace pluginfollow
