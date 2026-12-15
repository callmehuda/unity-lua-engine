// Bridge grid instantiation for the 'V2' return kind.
#include "bridges_grid.hpp"

namespace ule {
namespace {
const bool registered = (BridgeBuilder<V2>::Build(), true);
}
} // namespace ule
