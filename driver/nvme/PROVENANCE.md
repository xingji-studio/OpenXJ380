# NVMe flush and completion changes

The flush, completion validation, timeout, and DMA-lifetime changes are
first-party implementation code under the repository's Apache-2.0 license.
No external NVMe driver implementation was imported or translated. Tests compile
the production driver against an independently written emulated controller.

Protocol references are the public NVM Express specifications, owned by
NVM Express, Inc.: © 2008 to 2024 NVM Express, Inc. ALL RIGHTS RESERVED.
These references describe wire/register facts; neither specification text nor
external driver source is embedded in the kernel implementation.

- [NVM Express Base Specification 2.0e](https://nvmexpress.org/wp-content/uploads/NVM-Express-Base-Specification-2.0e-2024.07.29-Ratified.pdf): submission/completion queues, controller disable and ready transitions, command and completion identifiers, and Flush command ordering.
- [NVM Command Set Specification 1.0e](https://nvmexpress.org/wp-content/uploads/NVM-Express-NVM-Command-Set-Specification-1.0e-2024.07.29-Ratified.pdf): NVM Flush and read/write command fields, including NLB, Limited Retry, and FUA.

`IOBLKSYNC` now submits an actual namespace-specific NVM Flush command through
the same serialized I/O submission path used for reads and writes. It has no
PRPs, metadata buffer, or command-specific data words. A successful completion
requires both SC and SCT to be zero. A prior failed write or flush remains an
error until controller reinitialization; the driver does not hide it with a
later successful no-op.

The command wait polls the DMA completion phase on each spin and checks
the monotonic deadline every 256 spins. On the polled I/O completion queue
with at least 32 entries, it checks controller status every 2,048 spins
while pending. Admin and smaller queues retain the 256-spin status check.
The pre-submit and post-completion fatal status checks, queue identity checks
and 30-second timeout remain in force.

The serialized I/O path has at most one outstanding command. For queues of
at least 32 entries, it returns completion slots to the controller every
16 entries, at wrap and on command errors. This leaves room for the next
completion even on non-power-of-two queues. Each command, including Flush,
still waits for its own validated completion. Admin and small queues return
every slot immediately. Emergency polling still publishes each head directly.

The driver derives PRP
entries from the physical base of its page-aligned contiguous bounce allocation.
This shortcut applies only to driver-owned frames. Caller memory can be
unaligned or scattered and is still copied through the bounce buffer.

Reads can use up to 512 KiB per command and writes retain a 128 KiB ceiling.
The controller's smaller MDTS limit takes precedence. If a large read cannot
allocate the contiguous buffer or its PRP list, the driver reduces the chunk
size before submission and keeps the smaller limit for the remaining request.
It never retries a submitted command on this path.

The synchronous I/O mutex protects one idle allocation shared by the normal
transfer path. This retains at most 512 KiB of data and one 4 KiB PRP page.
An operation removes the allocation from the slot before submission, clears
the requested read range, and chooses the PRP2 form for the current length.
Only successful completion under the mutex puts the allocation back. Boot
probes without the mutex use temporary allocations. Emergency I/O continues
to use its own reserved page.

Timeout and fatal/protocol failures take the controller offline and attempt
CC.EN=0, then wait for CSTS.RDY=0 using CAP.TO. I/O uses driver-owned bounded
bounce buffers. If the controller does not acknowledge disable, outstanding
DMA buffers/PRP lists and queue allocations remain pinned; no later command is
submitted. This intentionally trades bounded retained memory for avoiding DMA
into freed or returned caller memory. Automatic recovery, PCI bus-master
isolation, hot unplug, and namespace re-enumeration are not implemented here.

Host ASan/UBSan tests cover real production command construction, status types,
queue/phase wrap, CID/QID validation, deadlines, sticky errors, successful and
failed controller quiescence, and late DMA into retained owned buffers. Physical
power-loss behavior remains subject to the device's implementation of Flush.
