// Bridge grid instantiation for the 'void' return kind.
#include "bridges_grid.hpp"

namespace ule {
namespace {
const bool registered = (BridgeBuilder<void>::Build(), true);
}
} // namespace ule
