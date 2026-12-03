# Contributing

This is an experimental, independently implemented driver for the AVerMedia
GC573. Keep hardware changes narrowly scoped and cite the register evidence in
`docs/protocol.md`. Do not add proprietary binaries, vendor source, captures,
EDID serial numbers or personal logs to commits.

Run `make` and `tools/test.sh` (protocol tests, daemon unit tests against
fakes and a simulated FPGA, Python tests and shell checks). `gc573d
--test-pattern` exercises the PipeWire nodes without a card. Hardware testing
is separate: a passing build, fake I/O harness, simulated FPGA or test pattern
is not evidence that HDMI video or sound actually works. Include kernel
version, sanitized PCI IDs, `gc573d --check` output, test modes, observed
frame/audio rates, DMA guard status, `start_read_max_us`/`start_read_late`
and the `gc573d` journal in hardware reports.

Never submit guessed DMA addresses. DMA addresses must be IOVAs the daemon
mapped through VFIO (`dma_alloc` in `daemon/vfio.c`); validate descriptor
lengths, allocate before enabling, and stop/drain before freeing. Preserve the
ability to stop a test and leave unrelated devices alone: never unbind a
driver other than vfio-pci. Do not bypass protected HDMI content.

Open a pull request with the problem, resulting behavior, test evidence and
remaining limitations. Hardware fixes should preserve working video, audio and
RGB while applications open/close the PipeWire nodes or the HDMI signal changes.
