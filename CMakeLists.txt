# Generated Cmake Pico project file

cmake_minimum_required(VERSION 3.13)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# == DO NOT EDIT THE FOLLOWING LINES for the Raspberry Pi Pico VS Code Extension to work ==
if(WIN32)
    set(USERHOME $ENV{USERPROFILE})
else()
    set(USERHOME $ENV{HOME})
endif()
set(sdkVersion 2.2.0)
set(toolchainVersion 14_2_Rel1)
set(picotoolVersion 2.2.0)
set(picoVscode ${USERHOME}/.pico-sdk/cmake/pico-vscode.cmake)
if (EXISTS ${picoVscode})
    include(${picoVscode})
endif()
# ====================================================================================

set(PICO_BOARD pico2_w CACHE STRING "Board type")

# Pull in Raspberry Pi Pico SDK (must be before project)
include(${PICO_SDK_PATH}/external/pico_sdk_import.cmake)


project(lab3 C CXX ASM)

# Initialise the Raspberry Pi Pico SDK
pico_sdk_init()

# -----------------------------------------------------------------
# FreeRTOS Kernel import  (DO THIS BEFORE add_executable(lab3))
# -----------------------------------------------------------------
set(FREERTOS_KERNEL_PATH "${CMAKE_CURRENT_LIST_DIR}/../lab02/FreeRTOS-Kernel")
include("FreeRTOS_Kernel_import.cmake")

# -----------------------------------------------------------------
# NFC LIBRARY (piconfc)
# -----------------------------------------------------------------
add_library(piconfc
    piconfc.c
    piconfc_PN532.c
    piconfc_I2C.c
    piconfc_NTAG.c
    piconfc_NDEF.c
)

target_include_directories(piconfc PUBLIC ${CMAKE_CURRENT_LIST_DIR})

target_link_libraries(piconfc
    PUBLIC
    pico_stdlib
    hardware_i2c
    pico_stdio 
    pico_flash
    hardware_pwm
    hardware_flash
    hardware_sync
)

# -----------------------------------------------------------------
# MAIN APPLICATION (lab3)
# -----------------------------------------------------------------
add_executable(lab3
    lab3.c
    attendance_helpers.c
)

pico_set_program_name(lab3 "lab3")
pico_set_program_version(lab3 "0.1")

# USB/UART settings
pico_enable_stdio_uart(lab3 1)
pico_enable_stdio_usb(lab3 0)

# Link NFC library + standard libs
target_link_libraries(lab3
    PRIVATE
    piconfc
    pico_stdlib
    hardware_i2c
    pico_stdio
    pico_flash
    hardware_pwm
    hardware_flash
    hardware_sync
    FreeRTOS-Kernel-Heap4
)

# -----------------------------------------------------------------
# Custom linker script to reserve flash for data storage
# -----------------------------------------------------------------

pico_set_linker_script(lab3 ${CMAKE_SOURCE_DIR}/memmap_custom.ld)

# Include project headers
target_include_directories(lab3 PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}
)

# Create .uf2/.elf/etc
pico_add_extra_outputs(lab3)
