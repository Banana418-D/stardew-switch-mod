#pragma once

/* v777: the plugin logging system has been removed.  This header survives
 * only as a no-op stub for the dormant diagnostic probes (s1a/s0area) that
 * still call AppendLine; every call compiles away and there is no ring, no
 * lock, no fs and no SVC.  The real implementation is archived in
 * .tmp/log_stripped/ and in git history. */
#include <cstdint>

namespace ringlog {
inline void Init(int) {}
inline void Append(const char*, ...) {}
inline void AppendLine(const char*) {}
}  // namespace ringlog
