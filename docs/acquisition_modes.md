# Acquisition modes

| Library mode | CLI | Start and stop |
|---|---|---|
| `Manual` | `--software` | Software commands over the DAQNavi connection. The standalone tool prompts for the output file and stops on Enter. |
| `Pfp0Gate` | Default | PFP0 rising starts. PFP0 falling stops. The CLI finalizes and re-arms after each completed run. |
| `Pf0StartPf1Stop` | Library only | Legacy two-pin mode. Defaults to PFP0 rising to start and PFP1 rising to stop. Trigger sources and edges are configurable in this mode. |

## Profile and routing

The SDK loads the Navigator profile before the library sets the selected channels, scan rate, continuous section count, section length, and trigger settings. In software mode, prepared settings are read back. The expected configuration uses two disabled triggers, the internal clock, the requested channel window and rate, and one record cycle. A mismatch fails startup.

For `Pfp0Gate`, the library sets rising and falling edges via the two AI triggers. After each `Prepare()`, it routes PFP0 to both chassis trigger junctions and checks their sources. Apply an external edge only after `startStreaming()` succeeds and the tool reports `ARMED`. Begin with PFP0 low. The chassis filter is shared between PFP inputs. The library requests 10 ms by default and the standalone tool requests 50 ms. The accepted configuration range is 40 ns through 84 ms. Choose a stable high interval comfortably longer than the filter and measure the delay for timing-sensitive use.

Use wiring and a level interface appropriate for the chassis. The project bench gate uses a conditioned 5 V signal from the PLC. A 24 V PLC output requires a level converter or isolated interface before the DAQ pin. [Bench procedure](HARDWARE_VERIFICATION.md#check-the-pfp0-gate)

## Optional PFP1 clock output

Set `exportSampleClockOnPfp1` or pass `--pfp1-clock` to the standalone tool. The library selects the internal acquisition clock, looks for a supported AI clock route, and verifies the PFP1 source and output direction before starting. An unavailable route fails startup. The legacy two-pin mode reserves PFP1 for stop and rejects clock export. Verify the signal at the pin before relying on it for external synchronization.

When export is disabled the library skips clock-output setup. Verify the physical pin state if the chassis has been used with another profile or previously enabled clock routing. The current code has no explicit PFP1 route reset at stop. [Clock checks](HARDWARE_VERIFICATION.md#check-pfp1-clock-output)

## Paths and finalization

Software mode writes the configured `outputPath` and truncates an existing destination. In hardware mode the library opens a file at arm time under `triggeredOutputDirectory`. The local arm time appears in the name, for example `vi_daq_20261208_142530_123.bin`. Existing names receive a numbered suffix. An unused arm can leave an empty file.

After a successful hardware arm, wait for the hardware stop or for a reported acquisition failure, then call `stopStreaming()` to finalize and release the session. Stop errors, DAQ read errors, data loss, and file write failures are available through `lastError()` and the session counters. [Lifecycle and ownership](LIBRARY_INTEGRATION.md#ownership-threads-and-errors)
