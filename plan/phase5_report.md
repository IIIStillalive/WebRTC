# Phase 5 — Unit tests and extension points

Completed 2026-12-03.

## Changes

- Added five CTest cases for jitter ordering, sequence wrap, duplicates, loss,
  bounded overflow, synthetic H.264 assembly and recovery, and queue close.
  H.264 checks compare Annex B bytes and exact counters. The queue test verifies
  blocked readers and writers wake and join, and queued items can be drained.
- Suppressed duplicates already in the jitter overflow queue before they can
  displace packets. An AU-boundary gap now enters IDR recovery. Empty STAP-A
  payloads count as malformed, and reset clears all partial AU state.
- Connected the keyframe request callback on the RTP worker and the decoder
  factory on the decoder worker. Reserved audio track and sender-clock
  interfaces. README documents the thread boundaries and payload copies.

## Build and verification

The original Ninja workflow could not finish in this session. Manifest install
was denied access to the vcpkg lock outside the workspace, and Ninja stalled
with manifest install disabled. The full CMake build succeeded with MSVC and
NMake using the already installed vcpkg packages.

```bat
call G:\VS\Common7\Tools\VsDevCmd.bat -arch=amd64 -host_arch=amd64
cmake -S . -B build-ninja/phase5-nmake -G "NMake Makefiles" -DCMAKE_BUILD_TYPE=Debug ^
      -DCMAKE_TOOLCHAIN_FILE=G:/vcpkg/scripts/buildsystems/vcpkg.cmake ^
      -DVCPKG_INSTALLED_DIR=G:/WebRTC/build/vcpkg_installed -DVCPKG_MANIFEST_INSTALL=OFF
cmake --build build-ninja/phase5-nmake
ctest --test-dir build-ninja/phase5-nmake --output-on-failure
```

All five CTest cases passed. The queue-close test passed 20 consecutive runs.
With the NMake binaries, the local MP4 and localhost RTP runs each displayed
30 frames, joined both workers and exited 0. The RTP run reported zero packet
loss and zero malformed packets. Logs are in
`build-ninja/phase5-nmake/{local,rtp}.log`.

## Follow-on work

Actual RTCP PLI/FIR transport, audio reception/playback, sender-side clock
synchronization and a hardware decoder backend remain future features.
The keyframe callback fires when an established stream enters recovery. Startup
reordering across a sequence wrap remains a known limitation when the first
packet already belongs to the post-wrap sequence range.
