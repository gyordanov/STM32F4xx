# PlatformIO's stm32cube builder passes no -mfpu/-mfloat-abi, so without this every float is done in software.
# Not in build_flags: those give -m options to the compiler only, and the linker needs them too to pick the
# hard-float libc/libm.
# From https://github.com/bisonactual/STM32F4xx (2d8e061).
Import("env")

fpu = ["-mfpu=fpv4-sp-d16", "-mfloat-abi=hard"]
env.Append(CCFLAGS=fpu, ASFLAGS=fpu, LINKFLAGS=fpu)
