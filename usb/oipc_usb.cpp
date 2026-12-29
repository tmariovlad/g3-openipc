/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Receive OpenIPC (wfb-ng) frames from an RTL8812EU USB adapter and forward them
 * as wrxfwd UDP datagrams on the loopback interface.
 */
#include "oipc_usb_devourer.h"
#include "oipc_usb_runner.h"

int main(int argc, char **argv)
{
    return oipc_usb_main_entry(argc, argv, oipc_usb_devourer_run);
}