#pragma once

#include "deckvox/daemon_helpers.hpp"

namespace deckvox {

// Run the continuous dictation daemon with the already-resolved configuration.
// Returns a process exit code (0 on clean exit/single-instance refusal, non-zero on init failure).
int run_daemon(DaemonConfig cfg);

// Diagnostic modes exposed by deckvox-daemon.
int daemon_test_buttons(double seconds);
int daemon_test_vad_wav(const fs::path& wav_path, const std::string& server_url,
                        const fs::path& vad_model);

}  // namespace deckvox
