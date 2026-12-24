# Install the target tool, not the native build-host executable.
# An absent dumpimage must fail the build rather than yield an incomplete image.
do_install_append_class-target() {
    install -m 0755 ${S}/tools/dumpimage ${D}${bindir}/dumpimage
}

FILES_${PN}_append_class-target = " ${bindir}/dumpimage"
