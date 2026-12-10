#!/system/bin/sh
# Run the host's Mali AIDL graphics allocator inside the Waydroid container:
# the container's own VINTF declares no AIDL allocator, and the A16 gralloc5
# path in libui needs one (it asks it for the mapper library suffix, then
# dlopens mapper.<suffix>.so through the sphal namespace, whose search path
# includes /vendor_extra/${LIB}/hw).  Its deps resolve from /vendor_extra;
# the AIDL NDK libs it links against (allocator-V2-ndk,
# graphics.common-V4-ndk) are in the A16 image already.
#
# Which allocator depends on the phone's vendor:
#   MediaTek (ansuz):   bin/hw/<soc>/android.hardware.graphics.allocator-V2-service-mediatek.*
#                       (the vendor image symlinks mapper.mediatek.so at /vendor_extra)
#   Google gs101 (bluejay): bin/hw/android.hardware.graphics.allocator-V2-service
#                       (mapper.pixel.so, found by the sphal search path directly)
V=/vendor_extra
LIBS=$V/lib64:$V/lib64/hw:/odm
ALLOC=$(ls $V/bin/hw/*/android.hardware.graphics.allocator-V2-service-mediatek.* 2>/dev/null | head -1)
if [ -n "$ALLOC" ]; then
    # The MTK allocator's Mali deps live in lib64/hw/<soc>, named like its dir.
    SOC=${ALLOC%/*}
    LIBS=$V/lib64/hw/${SOC##*/}:$LIBS
else
    for a in $V/bin/hw/android.hardware.graphics.allocator-V2-service-mediatek \
             $V/bin/hw/android.hardware.graphics.allocator-V2-service; do
        [ -x "$a" ] && ALLOC=$a && break
    done
fi
if [ -z "$ALLOC" ]; then
    echo "waydroid-gralloc: no AIDL graphics allocator in $V/bin/hw" > /dev/kmsg
    exit 1
fi
export LD_LIBRARY_PATH=$LIBS
exec "$ALLOC"
