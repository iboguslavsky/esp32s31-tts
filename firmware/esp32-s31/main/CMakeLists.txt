# SPDX-License-Identifier: Apache-2.0
set(R ${CMAKE_CURRENT_LIST_DIR}/../../..)
set(E ${R}/engine)

idf_component_register(SRCS main.c kt_dual_s31.c pcm5102_i2s.c pie_selftest.c bt_a2dp_source.c bt_audio.c ${E}/kt.c ${E}/g2p.c
                       INCLUDE_DIRS ${E} .
                       PRIV_REQUIRES esp_timer esp_psram esp_driver_i2s esp_driver_usb_serial_jtag console bt nvs_flash
                       EMBED_TXTFILES ${R}/test/sentences.txt)

option(KANTI_PLAIN_C "Leave the PIE vector unit out, to compare" OFF)
option(KANTI_TABLES_IN_FLASH "Place pre-unpacked kt_tables.h in Flash (saves 237 KB PSRAM, instant boot)" OFF)

set(VECTOR "")
if(NOT KANTI_PLAIN_C)
    set(VECTOR "-DKT_PIE_P4")
endif()

set(KT_TABLE_OPT "")
if(KANTI_TABLES_IN_FLASH)
    if(NOT EXISTS "${E}/kt_tables.h")
        message(FATAL_ERROR "KANTI_TABLES_IN_FLASH=ON requires ${E}/kt_tables.h (run 'make tables' in TTS/)")
    endif()
    set(KT_TABLE_OPT "-DKT_TABLES=\"kt_tables.h\"")
endif()

# Keep -ffp-contract=off so RISC-V FPU does not emit FMA and alter bit-exact PCM output.
set_source_files_properties(${E}/kt.c PROPERTIES COMPILE_OPTIONS
    "-O3;-ffp-contract=off;${VECTOR};-DKT_DUAL;-DKT_WEIGHTS=\"kt_weights.h\";${KT_TABLE_OPT};-include;esp_attr.h;-DKT_RAM_ATTR=EXT_RAM_BSS_ATTR")
set_source_files_properties(${E}/g2p.c PROPERTIES COMPILE_OPTIONS "-O2")
set_source_files_properties(kt_dual_s31.c PROPERTIES COMPILE_OPTIONS "-O2;-DKT_DUAL")
set_source_files_properties(pcm5102_i2s.c PROPERTIES COMPILE_OPTIONS "-O2")
set_source_files_properties(pie_selftest.c PROPERTIES COMPILE_OPTIONS "-O2;${VECTOR}")
set_source_files_properties(main.c PROPERTIES COMPILE_OPTIONS "-O2;${VECTOR}")
