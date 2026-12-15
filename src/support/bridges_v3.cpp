// Bridge grid instantiation for the 'V3' return kind.
#include "bridges_grid.hpp"

namespace ule {
namespace {
const bool registered = (BridgeBuilder<V3>::Build(), true);
}
} // namespace ule
