# SPDX-License-Identifier: BSD-3-Clause

from m5.objects.Ethernet import EtherInt
from m5.objects.PciDevice import PciDevice, PciMemBar
from m5.params import *


class Pvrdma(PciDevice):
    type = "Pvrdma"
    cxx_header = "dev/rdma/pvrdma.hh"
    cxx_class = "gem5::Pvrdma"

    VendorID = 0x15AD
    DeviceID = 0x0820
    Revision = 1
    SubsystemVendorID = VendorID
    SubsystemID = 1

    ClassCode = 0x02
    SubClassCode = 0x80
    ProgIF = 0x00

    InterruptPin = 0x01

    BAR0 = PciMemBar(size="16KiB")
    BAR1 = PciMemBar(size="256B")
    BAR2 = PciMemBar(size="2MiB")

    interface = EtherInt("PVRDMA Ethernet interface")

    hardware_address = Param.EthernetAddr(
        NextEthernetAddr, "PVRDMA MAC address"
    )
    companion_mac_word_swap = Param.Bool(
        False, "Swap bytes within companion NIC EEPROM words"
    )
    control_completion_latency = Param.Latency(
        "10us", "Conservative DSR and command PIO completion latency"
    )
    # 40 Gb/s x 100 us RTT is 500 KB = 122 4 KiB segments; 256 covers
    # twice that per QP.
    transport_window_segments = Param.Unsigned(
        256, "Maximum unacknowledged SEND segments per QP"
    )
    ack_coalesce_segments = Param.Unsigned(
        4, "Responder ACKs at least every N placed segments and at every "
        "message end"
    )
    max_outstanding_dma = Param.Unsigned(
        64, "Datapath DMA requests in flight device-wide"
    )
    rx_buffer_segments = Param.Unsigned(
        512, "Accepted receive segments awaiting placement; more are dropped"
    )
    rq_prefetch = Param.Unsigned(4, "RQ WQEs fetched ahead per QP")
    ring_trace = Param.String(
        "",
        "CSV in the output directory of RQ producer observations and "
        "RECV buffer writes ('' = none)",
    )
