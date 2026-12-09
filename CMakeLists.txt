cmake_minimum_required(VERSION 3.13)

# Wi-Fi credentials stay out of git: set WIFI_SSID / WIFI_PASSWORD on the command line,
# in the environment, or in wifi.local.cmake (gitignored, see wifi.local.cmake.example).
include(${CMAKE_CURRENT_LIST_DIR}/wifi.local.cmake OPTIONAL)
if(NOT DEFINED WIFI_SSID AND DEFINED ENV{WIFI_SSID})
    set(WIFI_SSID $ENV{WIFI_SSID})
endif()
if(NOT DEFINED WIFI_PASSWORD AND DEFINED ENV{WIFI_PASSWORD})
    set(WIFI_PASSWORD $ENV{WIFI_PASSWORD})
endif()
if(NOT WIFI_SSID)
    message(WARNING "WIFI_SSID is not set: the firmware builds but will not join a network")
    set(WIFI_SSID "")
    set(WIFI_PASSWORD "")
endif()

set(PICO_BOARD pico_w CACHE STRING "Board type")
include(pico_sdk_import.cmake)

project(xbox360_pad C CXX ASM)
set(CMAKE_C_STANDARD 11)
pico_sdk_init()

set(PAD_VERSION "0.3.1")

add_executable(xbox360_pad
    src/main.c
    src/xinput.c
    src/pad.c
    src/net.c
    src/log.c
    src/ota.c
    # libxsm3 (LGPL-2.1+, unmodified submodule): Xbox Security Method 3 answers
    external/libxsm3/xsm3.c
    external/libxsm3/usbdsec.c
    external/libxsm3/excrypt_des.c
    external/libxsm3/excrypt_parve.c
    external/libxsm3/excrypt_sha.c
)

target_include_directories(xbox360_pad PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}/src
    ${CMAKE_CURRENT_LIST_DIR}/external/libxsm3
)

target_compile_definitions(xbox360_pad PRIVATE
    WIFI_SSID="${WIFI_SSID}"
    WIFI_PASSWORD="${WIFI_PASSWORD}"
    PAD_VERSION="${PAD_VERSION}"
    XSM3_NO_DEBUGGING=1
    CYW43_HOST_NAME="xbox360-pad"
)

target_link_libraries(xbox360_pad PRIVATE
    pico_stdlib
    pico_unique_id
    pico_cyw43_arch_lwip_poll
    tinyusb_device
    hardware_watchdog
    hardware_flash
)

# USB belongs to the console: logs go to UART0 (GP0/GP1) and to the `log` command.
pico_enable_stdio_usb(xbox360_pad 0)
pico_enable_stdio_uart(xbox360_pad 1)

pico_add_extra_outputs(xbox360_pad)
