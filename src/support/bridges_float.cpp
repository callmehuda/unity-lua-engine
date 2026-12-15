// Bridge grid instantiation for the 'float' return kind.
#include "bridges_grid.hpp"

namespace ule {
namespace {
const bool registered = (BridgeBuilder<float>::Build(), true);
}
} // namespace ule
