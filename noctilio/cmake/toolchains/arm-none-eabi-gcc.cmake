# Noctilio — ARM Cortex-M55 cross-compile toolchain
# Pinned to match KIN firmware: Arm GNU 15.2.Rel1

set(CMAKE_SYSTEM_NAME Generic)
set(CMAKE_SYSTEM_PROCESSOR arm)

# Find the cross-compiler — prefer the pinned KIN toolchain
if(DEFINED ENV{ARM_GCC_PATH})
    set(TOOLCHAIN_PREFIX "$ENV{ARM_GCC_PATH}")
else()
    # Default: arm-none-eabi-gcc on PATH
    set(TOOLCHAIN_PREFIX "")
endif()

find_program(CMAKE_C_COMPILER   ${TOOLCHAIN_PREFIX}arm-none-eabi-gcc REQUIRED)
find_program(CMAKE_ASM_COMPILER ${TOOLCHAIN_PREFIX}arm-none-eabi-gcc REQUIRED)
find_program(CMAKE_AR           ${TOOLCHAIN_PREFIX}arm-none-eabi-ar  REQUIRED)
find_program(CMAKE_OBJCOPY      ${TOOLCHAIN_PREFIX}arm-none-eabi-objcopy REQUIRED)
find_program(CMAKE_SIZE         ${TOOLCHAIN_PREFIX}arm-none-eabi-size REQUIRED)

set(CMAKE_C_COMPILER_WORKS 1)

# Cortex-M55 + Helium/MVE + hard-float
set(MCU_FLAGS "-mthumb -mcpu=cortex-m55 -mfloat-abi=hard")

set(CMAKE_C_FLAGS_INIT   "${MCU_FLAGS}")
set(CMAKE_ASM_FLAGS_INIT "${MCU_FLAGS}")
set(CMAKE_EXE_LINKER_FLAGS_INIT "${MCU_FLAGS} -nostartfiles -static -fno-exceptions -Wl,--gc-sections")

set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)

# Noctilio is a static library — no startup/linker script needed
