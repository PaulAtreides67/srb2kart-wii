#!/bin/bash
# Builds the Wii .dol inside the devkitpro/devkitppc container.
# Usage (from Git Bash): ./build-wii.sh [extra make args, e.g. clean]
here="$(cd "$(dirname "$0")" && pwd -W 2>/dev/null || pwd)"
# --memory: if the build outgrows 5 GB the compiler is killed with an error
# instead of the whole Docker VM freezing (see ~/.wslconfig for the VM cap).
MSYS_NO_PATHCONV=1 docker run --rm --memory=5g --memory-swap=5g -v "$here:/work" -w /work/src devkitpro/devkitppc:latest \
	bash -c 'export PATH=$DEVKITPPC/bin:$DEVKITPRO/tools/bin:$PATH; make WII=1 PREFIX=powerpc-eabi -j$(nproc) "$@"' make "$@"
