# SPDX-License-Identifier: GPL-3.0-or-later
# The builder, GPU bundler and release signer must select the same application.
source_dir=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
repo_dir=$(CDPATH='' cd -- "$source_dir/../.." && pwd)
case "${CARRYSEED_IKERNEL:-release}" in
    release) output_dir="$repo_dir/build/mac-panel" ;;
    local) output_dir="$repo_dir/build/mac-panel-local" ;;
    *) echo "CARRYSEED_IKERNEL must be release or local." >&2; exit 1 ;;
esac
# The panel, runtime preparer and GPU signer must agree on the lab output.
if [ "${CARRYSEED_LAB_BUILD:-}" = 1 ]; then output_dir="$repo_dir/build/lab-panel"; fi
bundle_name=Carryseed
bundle="$output_dir/$bundle_name.app"
