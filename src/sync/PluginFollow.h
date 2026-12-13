#pragma once

// Follows a plugin's reading list named in /.crosspoint/follow.json.
// When the list's first book was read more recently than the one followed last,
// it is downloaded if missing and becomes the open book. Needs WiFi.
namespace pluginfollow {

// True when the open book changed.
bool follow();

}  // namespace pluginfollow
