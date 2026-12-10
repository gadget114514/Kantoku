#pragma once

#include <memory>

#include "core/rpc/pty_host.h"

namespace kantoku::gui {

// Creates the ConPTY (Windows) / POSIX PTY host used by the GUI's PTY tab.
// Only linked when the optional kantoku_pty module is enabled.
std::unique_ptr<rpc::IPtyHost> make_pty_host();

}  // namespace kantoku::gui
