# Contributing to tlfs

## License

tlfs is free software, distributed under the GNU General Public License version 2 only (`GPL-2.0-only`); see [LICENSE](LICENSE).

- Kernel code, the code shared by the kernel and the user space tools, and the user space tools are `GPL-2.0-only`.
- The user space API headers under `include/tlfs/` are `GPL-2.0 WITH Linux-syscall-note` ([LICENSES/Linux-syscall-note](LICENSES/Linux-syscall-note)), so programs of any license can include them to call tlfs through system calls and ioctls.
- Every source file starts with an SPDX line, for example `// SPDX-License-Identifier: GPL-2.0`. New files must carry one.

Copyright (C) 2026 Akira-TL and the tlfs contributors.

## Contributor License Agreement

Before your first contribution is merged, you need to sign the [tlfs Contributor License Agreement](CLA.md). You keep the copyright in your work; the agreement lets the maintainer relicense the project and offer it under additional terms, and commits that every public release including your work stays available as open source. Section 9 of the agreement explains how to sign; it takes one comment on your first pull request.

## Making a change

1. Open an issue first for anything larger than a small fix, so the design can be agreed before you write code.
2. Keep each commit to one purpose that can be understood, tested and reverted on its own.
3. Describe what the change does and why in the commit message, and reference the issue it addresses.
4. Build and run the tests before submitting: `scripts/build.sh` builds the module and tools and runs the unit tests; `scripts/test.sh` runs the QEMU cases. Add or update cases for the behavior you change.
5. Update the documentation under `docs/` together with the code it describes.
