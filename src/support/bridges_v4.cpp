// Bridge grid instantiation for the 'V4' return kind.
#include "bridges_grid.hpp"

namespace ule {
namespace {
const bool registered = (BridgeBuilder<V4>::Build(), true);
}
} // namespace ule
