# Keep existing packages and add the board-side FIT inspection utility.
IMAGE_INSTALL_append = " u-boot-mkimage"

# Optional output-format reduction; never changes the package selection.
include ${THISDIR}/zmht-compact.inc
