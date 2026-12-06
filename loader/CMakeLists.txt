# Pico handheld boot loader. Build on its own:
#   cmake -S loader -B build-loader -DPICO_BOARD=pico && cmake --build build-loader
cmake_minimum_required(VERSION 3.13)
include(pico_sdk_import.cmake)
project(handheld_loader C CXX ASM)
set(CMAKE_C_STANDARD 11)
if (NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE MinSizeRel)
endif()
pico_sdk_init()

add_executable(handheld_loader main.c lcd.c sd_spi.c fat.c)
target_compile_options(handheld_loader PRIVATE -Wall -Wextra -Wno-unused-parameter)
target_compile_definitions(handheld_loader PRIVATE
        PICO_PANIC_FUNCTION=   # no panic message printing
        PICO_TIME_DEFAULT_ALARM_POOL_DISABLED=1
)
# Same panel tuning knobs as the games (pass -DST7735_MADCTL=0x68 etc.)
foreach(V ST7735_MADCTL ST7735_INVERT ST7735_XOFF ST7735_YOFF)
    if (DEFINED ${V})
        target_compile_definitions(handheld_loader PRIVATE ${V}=${${V}})
    endif()
endforeach()
target_link_libraries(handheld_loader pico_runtime pico_time hardware_spi hardware_flash
        hardware_gpio hardware_watchdog hardware_resets hardware_sync)
pico_set_float_implementation(handheld_loader none)
pico_set_double_implementation(handheld_loader none)
pico_add_extra_outputs(handheld_loader)

# The loader must fit in front of the apps (HH_LOADER_SIZE in handheld_boot.h).
add_custom_command(TARGET handheld_loader POST_BUILD
        COMMAND ${CMAKE_COMMAND} -DBIN=$<TARGET_FILE_DIR:handheld_loader>/handheld_loader.bin
                -DLIMIT=16384 -P ${CMAKE_CURRENT_LIST_DIR}/cmake/check_size.cmake
        VERBATIM)
