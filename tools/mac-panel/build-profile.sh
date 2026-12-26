# SPDX-License-Identifier: GPL-3.0-or-later
# The builder, GPU bundler and release signer must select the same application.
source_dir=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
repo_dir=$(CDPATH='' cd -- "$source_dir/../.." && pwd)
ios=${CARRYSEED_IOS:-27}
case "$ios" in
    27) output_dir="$repo_dir/build/mac-panel"; bundle_name=Carryseed ;;
    26) output_dir="$repo_dir/build/mac-panel-ios26"; bundle_name=Carryseed-iOS26 ;;
    *) echo "CARRYSEED_IOS must be 26 or 27." >&2; exit 1 ;;
esac
bundle="$output_dir/$bundle_name.app"
