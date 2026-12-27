#pragma once

#include <string>

namespace max::daemon::http {

/**
 * Rewrites known file-hoster landing page URLs (Pixeldrain, Google Drive,
 * Dropbox, GitHub) into direct download URLs without network I/O.
 * Returns true if `url` was rewritten into `out_url`.
 */
bool rewrite_hoster_url(const std::string &url, std::string &out_url);

/**
 * Resolves a hoster URL (including MediaFire HTML downloadButton /
 * data-scrambled-url extraction) into a direct binary download URL.
 * Returns `url` unchanged if no rewrite applies or resolution fails.
 */
std::string resolve_direct_download_url(const std::string &url);

} // namespace max::daemon::http
