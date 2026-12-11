cmake_minimum_required(VERSION 3.20)
project(MacLDACPlayer C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_OSX_ARCHITECTURES "arm64")

find_package(PkgConfig REQUIRED)
pkg_check_modules(LIBUSB REQUIRED IMPORTED_TARGET libusb-1.0)
pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET libavformat libavcodec libavutil libswresample)

# 1. Build Sony libldac as a static library (avoids dylib @rpath issues in SwiftUI .app)
set(LDAC_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/third_party/ldacBT/libldac)
add_library(ldacBT_static STATIC
    ${LDAC_ROOT}/src/ldaclib.c
    ${LDAC_ROOT}/src/ldacBT.c
    ${LDAC_ROOT}/abr/src/ldacBT_abr.c
)
target_include_directories(ldacBT_static PUBLIC
    ${LDAC_ROOT}/inc
    ${LDAC_ROOT}/abr/inc
)
target_compile_options(ldacBT_static PRIVATE -Wno-deprecated-declarations -Wno-unused-variable -O2)
target_link_libraries(ldacBT_static PUBLIC m)

# 2. Gather BTstack Core + Classic + AVDTP/A2DP/AVRCP + Libusb Transport + Realtek Chipset
set(BTSTACK_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/third_party/btstack)
file(GLOB BTSTACK_SRC
    "${BTSTACK_ROOT}/src/*.c"
    "${BTSTACK_ROOT}/src/classic/*.c"
    "${BTSTACK_ROOT}/platform/posix/btstack_run_loop_posix.c"
    "${BTSTACK_ROOT}/platform/posix/btstack_tlv_posix.c"
    "${BTSTACK_ROOT}/platform/posix/hci_dump_posix_fs.c"
    "${BTSTACK_ROOT}/platform/posix/hci_dump_posix_stdout.c"
    "${BTSTACK_ROOT}/platform/posix/wav_util.c"
    "${BTSTACK_ROOT}/platform/libusb/hci_transport_h2_libusb.c"
    "${BTSTACK_ROOT}/chipset/realtek/btstack_chipset_realtek.c"
    "${BTSTACK_ROOT}/3rd-party/bluedroid/encoder/srce/*.c"
    "${BTSTACK_ROOT}/3rd-party/bluedroid/decoder/srce/*.c"
)

# Exclude LE/Mesh/unused optional files if any pull in missing BLE symbols
list(FILTER BTSTACK_SRC EXCLUDE REGEX ".*btstack_hid_parser\\.c$")
list(FILTER BTSTACK_SRC EXCLUDE REGEX ".*btstack_lc3.*\\.c$")
list(FILTER BTSTACK_SRC EXCLUDE REGEX ".*btstack_crypto\\.c$")
list(FILTER BTSTACK_SRC EXCLUDE REGEX ".*btstack_audio_generator\\.c$")
list(FILTER BTSTACK_SRC EXCLUDE REGEX ".*btstack_audio_player\\.c$")
list(FILTER BTSTACK_SRC EXCLUDE REGEX ".*btstack_audio_song\\.c$")
list(FILTER BTSTACK_SRC EXCLUDE REGEX ".*btstack_sample_rate_compensation\\.c$")
list(FILTER BTSTACK_SRC EXCLUDE REGEX ".*pbap_client\\.c$")
list(FILTER BTSTACK_SRC EXCLUDE REGEX ".*goep_.*\\.c$")
list(FILTER BTSTACK_SRC EXCLUDE REGEX ".*obex_.*\\.c$")
list(FILTER BTSTACK_SRC EXCLUDE REGEX ".*avrcp_cover_art.*\\.c$")
list(FILTER BTSTACK_SRC EXCLUDE REGEX ".*hfp_.*\\.c$")
list(FILTER BTSTACK_SRC EXCLUDE REGEX ".*hsp_.*\\.c$")
list(FILTER BTSTACK_SRC EXCLUDE REGEX ".*hid_.*\\.c$")
list(FILTER BTSTACK_SRC EXCLUDE REGEX ".*bnep\\.c$")
list(FILTER BTSTACK_SRC EXCLUDE REGEX ".*pan\\.c$")

# 3. Core Static Library (for CLI & SwiftUI App)
add_library(ldac_core STATIC
    ${BTSTACK_SRC}
    core_engine/usb_dongle.c
    core_engine/a2dp_ldac_src.c
    core_engine/sony_mdr.c
    core_engine/audio_decoder.c
    core_engine/engine_main.c
)

target_include_directories(ldac_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/core_engine
    ${BTSTACK_ROOT}/src
    ${BTSTACK_ROOT}/src/classic
    ${BTSTACK_ROOT}/platform/posix
    ${BTSTACK_ROOT}/platform/libusb
    ${BTSTACK_ROOT}/chipset/realtek
    ${BTSTACK_ROOT}/3rd-party/bluedroid/encoder/include
    ${BTSTACK_ROOT}/3rd-party/bluedroid/decoder/include
    ${BTSTACK_ROOT}/3rd-party/yxml
)

target_compile_options(ldac_core PRIVATE -O2 -Wno-deprecated-declarations)

target_link_libraries(ldac_core PUBLIC
    ldacBT_static
    PkgConfig::LIBUSB
    PkgConfig::FFMPEG
    "-framework CoreFoundation"
    "-framework IOKit"
)

# 4. Headless CLI Test Binary (Phase 2 Verification)
add_executable(ldac_cli_test
    core_engine/cli_test_main.c
)
target_link_libraries(ldac_cli_test PRIVATE ldac_core)

# 5. CoreAudio Virtual Output Driver (AudioServerPlugIn: MacLDACAudio.driver)
add_library(MacLDACAudio MODULE
    hal_driver/MacLDACAudioDriver.c
)
set_target_properties(MacLDACAudio PROPERTIES
    BUNDLE TRUE
    BUNDLE_EXTENSION "driver"
    OUTPUT_NAME "MacLDACAudio"
    MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_SOURCE_DIR}/hal_driver/Info.plist"
)
target_compile_options(MacLDACAudio PRIVATE -O2 -Wall -Wextra -Wno-unused-parameter)
target_link_libraries(MacLDACAudio PRIVATE
    "-framework CoreAudio"
    "-framework CoreFoundation"
    "-Wl,-exported_symbol,_MacLDACAudioFactory"
)
