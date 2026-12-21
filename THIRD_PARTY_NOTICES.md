# Third-Party Notices

TurboMedia first-party code is licensed under the Apache License 2.0.
The components below retain their upstream license terms.

| Component | Repository path | Upstream license | Notes |
| --- | --- | --- | --- |
| CRoaring | `vendor/croar/` | Apache-2.0 OR MIT | License notices are embedded in the amalgamated source. |
| SQLite Lemon parser generator | `vendor/lemon/`, `tools/lemon/` | Public-domain dedication | The source headers explicitly disclaim copyright. |
| Monocypher | `vendor/monocypher/` | BSD-2-Clause OR CC0-1.0 | Upstream license notices are embedded in the source. |
| Unity | `vendor/unity/` | MIT | Upstream source retains its MIT SPDX/license notice. |
| SaltsBase device media | `device_io/capture_playback/` | Apache-2.0 | Native capture and playback source imported from SaltsBase at `a455aa90bb2ad5d094567c1a9b6367b31c1ac34c`. |
| [LinnetTTS v0.3.0](https://github.com/VoxRT/LinnetTTS/releases/tag/v0.3.0) | External SDK for `rtc-xml-linnet` | Apache-2.0 | Optional unmodified C runtime, [weights-v2 and built-in voices](https://github.com/VoxRT/LinnetTTS/releases/tag/weights-v2). Preserve upstream LICENSE and NOTICE when distributing them. |

Dependencies downloaded by vcpkg or another package manager are not relicensed
by TurboMedia and remain governed by their respective upstream licenses.
