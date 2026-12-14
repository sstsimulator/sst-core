# -*- coding: utf-8 -*-
#
# Copyright 2009-2026 NTESS. Under the terms
# of Contract DE-NA0003525 with NTESS, the U.S.
# Government retains certain rights in this software.
#
# Copyright (c) 2009-2026, NTESS
# All rights reserved.
#
# This file is part of the SST software package. For license
# information, see the LICENSE file in the top level directory of the
# distribution.

from sst_unittest import *
from sst_unittest_support import *

have_mpi = sst_core_config_include_file_get_value(define="SST_CONFIG_HAVE_MPI", type=int, default=0, disable_warning=True) == 1


# Parsing of the mpi-max-message-size option, which only exists in builds with MPI. The transfers using small message
# sizes are tested by the Payload tests.
@unittest.skipIf(not have_mpi, "MPI is not included as part of this build")
class testcase_MpiMessageSize(SSTTestCase):

    def setUp(self):
        super(type(self), self).setUp()
        # Put test based setup code here. it is called once before every test

    def tearDown(self):
        # Put test based teardown code here. it is called once after every test
        super(type(self), self).tearDown()

#####

    # Sizes without units are in bytes, and SI prefixes are allowed with or without units of B
    def test_MpiMessageSize_bytes(self):
        self.message_size_test_template("bytes", "65536")

    def test_MpiMessageSize_prefix(self):
        self.message_size_test_template("prefix", "64Ki")

    def test_MpiMessageSize_prefix_bytes(self):
        self.message_size_test_template("prefix_bytes", "64KiB")

    def test_MpiMessageSize_bits(self):
        self.message_size_test_template("bits", "64Kib", "size must be in bytes, not bits")

    def test_MpiMessageSize_too_small(self):
        self.message_size_test_template("too_small", "63B", "size must be between 64B and")

    def test_MpiMessageSize_too_large(self):
        self.message_size_test_template("too_large", "3GiB", "size must be between 64B and")

    def test_MpiMessageSize_wrong_units(self):
        self.message_size_test_template("wrong_units", "64s", "size must have units of bytes")

    def test_MpiMessageSize_invalid(self):
        self.message_size_test_template("invalid", "abc", "For option \"mpi-max-message-size\"")

#####

    # If error is given, the option is rejected and error is part of the error message. Otherwise the simulation runs.
    def message_size_test_template(self, testtype, size, error=None):
        testsuitedir = self.get_testsuite_dir()
        outdir = test_output_get_run_dir()

        sdlfile = "{0}/test_Component.py".format(testsuitedir)
        outfile = "{0}/test_MpiMessageSize_{1}.out".format(outdir, testtype)
        errfile = "{0}/test_MpiMessageSize_{1}.err".format(outdir, testtype)
        options = "--mpi-max-message-size={0}".format(size)

        if error is None:
            self.run_sst(sdlfile, outfile, errfile, other_args=options)
            self.assertTrue(self.file_contains(outfile, "Simulation is complete"),
                            "Simulation did not complete in {0}".format(outfile))
        else:
            self.run_sst(sdlfile, outfile, errfile, other_args=options, expected_rc=1)
            self.assertTrue(self.file_contains(errfile, error),
                            "Error \"{0}\" not printed in {1}".format(error, errfile))

    def file_contains(self, filename, text):
        with open(filename) as fp:
            return any(text in line for line in fp)
