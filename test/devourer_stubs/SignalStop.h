/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef TEST_DEVOURER_STUBS_SIGNALSTOP_H
#define TEST_DEVOURER_STUBS_SIGNALSTOP_H

#include <atomic>

extern std::atomic<bool> g_devourer_should_stop;
void install_devourer_signal_handlers();

#endif
