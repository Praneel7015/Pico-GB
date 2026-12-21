cmake_minimum_required(VERSION 3.13...3.23)

include(pico_sdk_import.cmake)

project(RP2040_GB C CXX ASM)
set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)

pico_sdk_init()

add_subdirectory(ext/FatFs_SPI build)

option(PICO_GB_COLOR "Game Boy Color support (Peanut-GB CGB extension)" ON)
option(USE_ST7735 "Build for a 1.8in ST7735 128x160 instead of the ILI9225" OFF)
# ST7735 tuning, e.g. cmake -DUSE_ST7735=ON -DST7735_GB_MODE=1 -DST7735_MADCTL=0xA0
set(ST7735_GB_MODE   0      CACHE STRING "0 fit with bars, 1 stretch, 2 crop")
set(ST7735_BAR_COLOR 0x0000 CACHE STRING "RGB565 colour of the bars")
set(ST7735_MADCTL    0x60   CACHE STRING "Orientation/colour order: 0x60 (SD slot up), 0xA0 (SD slot down); BGR panels: 0x68, 0xA8")
set(ST7735_XOFF      0      CACHE STRING "Column offset (green-tab panels: 1 or 2)")
set(ST7735_YOFF      0      CACHE STRING "Row offset (green-tab panels: 1 or 2)")
set(ST7735_INVERT    0      CACHE STRING "1 if colours look inverted")
set(ST7735_SPI_DIV   12     CACHE STRING "SPI clock = 266 MHz / this (even). 12 = 22 MHz, 8 = 33 MHz")
if(USE_ST7735)
    set(LCD_DRIVER_SRC src/mk_st7735.c)
else()
    set(LCD_DRIVER_SRC src/mk_ili9225.c)
endif()

add_executable(RP2040_GB
        src/main.c
        ${LCD_DRIVER_SRC}
        ext/minigb_apu/minigb_apu.c
        ext/i2s/i2s.c
)

pico_generate_pio_header(RP2040_GB ${CMAKE_CURRENT_LIST_DIR}/ext/i2s/audio_i2s.pio)

target_include_directories(RP2040_GB PRIVATE inc ext/minigb_apu ext/i2s)

target_link_libraries(RP2040_GB
        FatFs_SPI
        pico_stdlib pico_stdio pico_bootrom pico_multicore pico_stdio  pico_multicore
        hardware_clocks hardware_pio hardware_vreg hardware_pio
        hardware_sync hardware_pll hardware_spi hardware_irq hardware_dma hardware_flash
        pico_binary_info)
target_compile_definitions(RP2040_GB PRIVATE
        PARAM_ASSERTIONS_DISABLE_ALL=1
        PICO_ENTER_USB_BOOT_ON_EXIT=1
        PICO_STDIO_ENABLE_CRLF_SUPPORT=0
        PICO_STDIO_DEFAULT_CRLF=0
        PICO_PRINTF_SUPPORT_FLOAT=0
        PICO_PRINTF_SUPPORT_EXPONENTIAL=0
        PICO_PRINTF_SUPPORT_LONG_LONG=1
        PICO_PRINTF_SUPPORT_PTRDIFF_T=0
        PEANUT_FULL_GBC_SUPPORT=$<BOOL:${PICO_GB_COLOR}>
        USE_ST7735=$<BOOL:${USE_ST7735}>
        ST7735_GB_MODE=${ST7735_GB_MODE}
        ST7735_BAR_COLOR=${ST7735_BAR_COLOR}
        ST7735_MADCTL=${ST7735_MADCTL}
        ST7735_XOFF=${ST7735_XOFF}
        ST7735_YOFF=${ST7735_YOFF}
        ST7735_INVERT=${ST7735_INVERT}
        ST7735_SPI_DIV=${ST7735_SPI_DIV})

function(pico_add_verbose_dis_output TARGET)
	add_custom_command(TARGET ${TARGET} POST_BUILD
		COMMAND ${CMAKE_OBJDUMP} -h $<TARGET_FILE:${TARGET}> >$<IF:$<BOOL:$<TARGET_PROPERTY:${TARGET},OUTPUT_NAME>>,$<TARGET_PROPERTY:${TARGET},OUTPUT_NAME>,$<TARGET_PROPERTY:${TARGET},NAME>>.dis
		COMMAND ${CMAKE_OBJDUMP} -drwCSl $<TARGET_FILE:${TARGET}> >>$<IF:$<BOOL:$<TARGET_PROPERTY:${TARGET},OUTPUT_NAME>>,$<TARGET_PROPERTY:${TARGET},OUTPUT_NAME>,$<TARGET_PROPERTY:${TARGET},NAME>>.dis
		)
endfunction()

option(HANDHELD_APP "Link behind the boot loader in loader/ (put the .uf2 on the SD card)" OFF)
if (HANDHELD_APP)
	include(${CMAKE_CURRENT_LIST_DIR}/loader/cmake/handheld_app.cmake)
	handheld_app(RP2040_GB COPY_TO_RAM)
else()
	pico_set_binary_type(RP2040_GB copy_to_ram)
endif()
#pico_set_binary_type(RP2040_GB no_flash)
pico_enable_stdio_usb(RP2040_GB 1)
pico_enable_stdio_uart(RP2040_GB 0)
pico_add_verbose_dis_output(RP2040_GB)
pico_add_bin_output(RP2040_GB)
pico_add_uf2_output(RP2040_GB)
