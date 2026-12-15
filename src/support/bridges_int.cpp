// Bridge grid instantiation for the 'int64_t' return kind.
#include "bridges_grid.hpp"

namespace ule {
namespace {
const bool registered = (BridgeBuilder<int64_t>::Build(), true);
}
} // namespace ule
