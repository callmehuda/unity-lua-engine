// Bridge grid instantiation for the 'double' return kind.
#include "bridges_grid.hpp"

namespace ule {
namespace {
const bool registered = (BridgeBuilder<double>::Build(), true);
}
} // namespace ule
