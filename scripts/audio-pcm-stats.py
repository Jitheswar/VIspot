#!/usr/bin/env python3
"""Measure a PipeWire-Pulse sink input without storing captured audio."""

import argparse
import array
import json
import math
import select
import subprocess
import sys
import time


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("sink_input", type=int, help="index from pactl list short sink-inputs")
    parser.add_argument("--seconds", type=int, default=5)
    args = parser.parse_args()
    if args.seconds <= 0:
        parser.error("--seconds must be positive")

    streams = json.loads(subprocess.check_output(["pactl", "-f", "json", "list", "sink-inputs"]))
    stream = next((item for item in streams if item["index"] == args.sink_input), None)
    if stream is None or stream["corked"]:
        parser.error("sink input must exist and be uncorked")

    native_format, channels, rate = stream["sample_specification"].split()
    channels, rate = int(channels.removesuffix("ch")), int(rate.removesuffix("Hz"))
    props = stream["properties"]
    print(f"index={args.sink_input} pid={props.get('application.process.id', '?')} "
          f"app={props.get('application.name', '?')} native={native_format} "
          f"channels={channels} rate={rate} sink={stream['sink']}", flush=True)

    # A direct monitor targets just this stream. Keep its rate and channel count
    # so that the recorder cannot turn mono or resampled data into stereo 48 kHz.
    cmd = ["parec", "--raw", "--format=float32le", f"--channels={channels}", f"--rate={rate}",
           f"--monitor-stream={args.sink_input}", "--latency-msec=100"]
    started = time.monotonic()
    with subprocess.Popen(cmd, stdout=subprocess.PIPE) as capture:
        try:
            for block in range(args.seconds):
                # timeout applies to each block, including a stream that corks mid-run.
                data = bytearray()
                deadline = time.monotonic() + 4
                block_bytes = rate * channels * 4
                while len(data) < block_bytes:
                    remaining = deadline - time.monotonic()
                    if remaining <= 0 or not select.select([capture.stdout], [], [], remaining)[0]:
                        raise TimeoutError("timed out waiting for PCM")
                    chunk = capture.stdout.read1(block_bytes - len(data))
                    if not chunk:
                        raise EOFError("capture closed")
                    data.extend(chunk)
                pcm = array.array("f", data)
                if sys.byteorder != "little":
                    pcm.byteswap()
                values = []
                for channel in range(channels):
                    signal = pcm[channel::channels]
                    rms = math.sqrt(sum(sample * sample for sample in signal) / rate)
                    peak = max(map(abs, signal))
                    values.append(f"ch{channel + 1}_rms={rms:.6f} ch{channel + 1}_peak={peak:.6f}")
                # Dropouts: runs of >= 32 all-zero frames between non-silent
                # audio (an underrun filled with silence). The largest
                # frame-to-frame step flags clicks from dropped or repeated PCM.
                gaps, run, seen, step, prev = 0, 0, False, 0.0, None
                for i in range(0, len(pcm) - channels + 1, channels):
                    frame = pcm[i:i + channels]
                    if prev is not None:
                        step = max(step, max(abs(a - b) for a, b in zip(frame, prev)))
                    prev = frame
                    if any(frame):
                        if seen and run >= 32:
                            gaps += 1
                        seen, run = True, 0
                    else:
                        run += 1
                print(f"t={time.monotonic() - started:.3f}s block={block + 1} "
                      + " ".join(values) + f" zero_gaps={gaps} max_step={step:.4f}", flush=True)
        except (TimeoutError, EOFError) as error:
            print(error, file=sys.stderr)
            return 1
        finally:
            if capture.poll() is None:
                capture.terminate()
    return 0


if __name__ == "__main__":
    sys.exit(main())
