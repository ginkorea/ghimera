# Source from the Linux build tools with pipefail enabled.
extract_build_rpm() {
    local package=$1
    shift
    rpm2cpio "$package" | {
        # cpio stops at the trailer. Consume the padding so the writer can
        # finish and a genuine failure from either tool still fails the build.
        cpio --quiet --no-absolute-filenames -idm "$@" || exit 1
        cat >/dev/null
    }
}
