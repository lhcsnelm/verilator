#!/usr/bin/env python3
# DESCRIPTION: Verilator: Verilog Test driver/expect definition
#
# This program is free software; you can redistribute it and/or modify it
# under the terms of either the GNU Lesser General Public License Version 3
# or the Perl Artistic License Version 2.0.
# SPDX-FileCopyrightText: 2024 Wilson Snyder
# SPDX-License-Identifier: LGPL-3.0-only OR Artistic-2.0

import os

import vltest_bootstrap

test.scenarios('vlt')

# The solver conversation is tested, so randomize() is not solved in process
os.environ['VERILATOR_SOLVER_NATIVE'] = '0'
test.top_filename = "t/t_constraint.v"

test.compile()

test.execute(run_env='VERILATOR_SOLVER=someimaginarysolver', fails=True)

# Not using golden file, as may get spurious pipe messages, see issue #6273
test.file_grep(test.run_log_filename, r'Unable to communicate with SAT solver')

test.passes()
