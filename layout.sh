#!/bin/bash
# OneiOS's own scripts and its tool expect OneiOS's folder names. This makes them as links beside this repository's
# names (git ignores them). Not run as part of any build of ours: see the README, "The kernel".
set -eu
cd "$(dirname "$0")"
mkdir -p tools kernel/patches
ln -sfn ../kernel/tool tools/oneios-tool
ln -sfn ../hosted-patches kernel/patches/oneios-hosted
ln -sfn kernel/drivers drivers
ln -sfn engine/runtime runtime
echo "links: tools/oneios-tool, kernel/patches/oneios-hosted, drivers, runtime"
