cmake_minimum_required(VERSION 3.14)

include($ENV{PICO_SDK_PATH}/pico_sdk_import.cmake)

project(pico_freertos C CXX ASM)
set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)

pico_sdk_init()

include(FreeRTOS_Kernel_import.cmake)

add_executable(pico_freertos
    main.c
)

target_include_directories(pico_freertos PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}
)

target_link_libraries(pico_freertos
    pico_stdlib
    hardware_uart
    hardware_dma
    FreeRTOS-Kernel-Heap4
)

pico_enable_stdio_usb(pico_freertos 1)
pico_enable_stdio_uart(pico_freertos 0)

pico_add_extra_outputs(pico_freertos)