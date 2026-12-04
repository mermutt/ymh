#pragma once

// Low-level terminal attention primitive (07 §5.1 / 10 §8.3). The agent tool
// runs in the workspace daemon, which has no terminal; the client that owns the
// tty calls this after rendering a notification event.

namespace ymh {

// Writes one BEL (0x07) to `fd` only when it is a tty. Returns true iff the
// byte was written. Never throws; a closed/redirected fd is a silent no-op.
[[nodiscard]] bool write_bell(int fd) noexcept;

} // namespace ymh
