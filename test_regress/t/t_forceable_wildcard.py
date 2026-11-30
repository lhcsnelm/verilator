#!/usr/bin/env python3
# DESCRIPTION: Verilator: Verilog Test driver/expect definition
#
# This program is free software; you can redistribute it and/or modify it
# under the terms of either the GNU Lesser General Public License Version 3
# or the Perl Artistic License Version 2.0.
# SPDX-FileCopyrightText: 2026 Wilson Snyder
# SPDX-License-Identifier: LGPL-3.0-only OR Artistic-2.0

import vltest_bootstrap

test.scenarios('vlt')

test.compile(verilator_flags2=['--binary', 't/t_forceable_wildcard.vlt'])

root_h = test.obj_dir + "/" + test.vm_prefix + "___024root.h"
for name in ("sig", "arr", "pstruct"):
    test.file_grep(root_h, r'\bt__DOT__' + name + r'__VforceEn\b')
for name in ("str", "reals", "PNAME", "PWIDTH", "refd"):
    test.file_grep_not(root_h, r'\bt__DOT__' + name + r'__VforceEn\b')

test.execute()

test.passes()
