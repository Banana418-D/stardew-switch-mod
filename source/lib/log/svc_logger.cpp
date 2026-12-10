#include "svc_logger.hpp"

#include <common.hpp>

namespace exl::log {

/* v777: no plugin logging.  Keep the symbol so the framework's abort/assert
 * paths still link, but emit nothing (no svcOutputDebugString). */
void SvcLogger::LogRaw(std::string_view) {
}

}  // namespace exl::log
