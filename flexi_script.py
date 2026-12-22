import glob
import os
import shutil

Import("env")

# Custom HEX from ELF
env.AddPostAction(
    "$BUILD_DIR/${PROGNAME}.elf",
    env.VerboseAction(" ".join([
        "$OBJCOPY", "-O", "ihex", "-R", ".eeprom", 
        '"$BUILD_DIR/${PROGNAME}.elf"', '"$BUILD_DIR/${PROGNAME}.hex"'
    ]), "Building $BUILD_DIR/${PROGNAME}.hex")
)

# Custom UF2 from BIN
def after_build(source, target, env): 
    print("Building $BUILD_DIR/${PROGNAME}.uf2")
    env.Execute("python uf2conv.py -c -b 0x08010000 -f 0x57755a57 $BUILD_DIR/firmware.bin --output $BUILD_DIR/${PROGNAME}.uf2")
    # A copy whose name says what it is (flexi_version.py)
    if "FLEXI_VERSION" in env:
        for old in glob.glob(env.subst("$BUILD_DIR/grblHAL-*.uf2")):
            os.remove(old)
        shutil.copy(env.subst("$BUILD_DIR/${PROGNAME}.uf2"), env.subst("$BUILD_DIR/grblHAL-${FLEXI_VERSION}.uf2"))

env.AddPostAction("buildprog", after_build)