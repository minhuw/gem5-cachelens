from m5.params import *
from m5.proxy import *
from m5.SimObject import SimObject


class RubyDmaProbe(SimObject):
    type = "RubyDmaProbe"
    cxx_header = "mem/ruby/system/RubyDmaProbe.hh"
    cxx_class = "gem5::ruby::RubyDmaProbe"

    line_bytes = Param.UInt32(Parent.block_size_bytes, "cache line size")
    max_lines = Param.UInt64(
        1 << 23, "most DMA-written, not yet CPU-touched lines tracked"
    )
    sample_file = Param.String(
        "", "binary W sample file in the output directory ('' = none)"
    )
    llc_file = Param.String(
        "",
        "binary LLC outcome file of the W samples, one record per "
        "sample_file record ('' = none; needs sample_file)",
    )
    victim_file = Param.String(
        "",
        "binary record of every LLC deallocation (LlcStreams.hh; '' = none)",
    )
    l2_request_file = Param.String(
        "",
        "prefix of the per private L2 request files <prefix>-c<version>.bin "
        "(LlcStreams.hh; '' = none)",
    )
