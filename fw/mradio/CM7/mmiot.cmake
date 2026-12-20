set(MMIOT_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/../../mm-iot-sdk/framework)
set(MMIOT_SHIMS ${MMIOT_ROOT}/src/platforms/mm-ekh08-h753/mm_shims)
set(MMIOT_FW ${MMIOT_ROOT}/morsefirmware)
set(MMIOT_FW_MBIN mm6108.mbin)
# Quectel's calibration for the FGH100M-H on the board, converted from morse-firmware bcf/quectel with convert-bin-to-mbin.py
# ask kevin on slack for access to the bcf repo
include(FetchContent)
set(MMIOT_BCF_REPO "git@github.com:kevinjin0420/mradio-bcf.git" CACHE STRING "Private repo holding the board configuration")
set(MMIOT_BCF_TAG "ac94a853a75b0d6823d259aef340258e0bed8a67" CACHE STRING "Commit of the board configuration repo")
FetchContent_Declare(mradio_bcf
    GIT_REPOSITORY ${MMIOT_BCF_REPO}
    GIT_TAG ${MMIOT_BCF_TAG}
    GIT_PROGRESS TRUE
)
FetchContent_MakeAvailable(mradio_bcf)
set(MMIOT_BCF_DIR ${mradio_bcf_SOURCE_DIR}/dist)
set(MMIOT_BCF_MBIN bcf_fgh100mhaamd.mbin)

# morselib fixes, patched directly into the submodule
set(MORSELIB_PATCHES
    # one blocked TX sender woken per unpause, which halves throughput with a second sender
    ${CMAKE_CURRENT_SOURCE_DIR}/mmiot/morselib-tx-wake.patch
    # an AP restarted with mmwlan_shutdown() asserts on a NULL station once traffic resumes
    ${CMAKE_CURRENT_SOURCE_DIR}/mmiot/morselib-null-connection.patch
    # the chip has left both a scan and a scan abort unfinished forever, so the host ends them
    ${CMAKE_CURRENT_SOURCE_DIR}/mmiot/morselib-scan-timeouts.patch
    # mmwlan_shutdown() waited forever on a chip that never confirmed the scan abort
    ${CMAKE_CURRENT_SOURCE_DIR}/mmiot/morselib-shutdown-timeout.patch
    # the idle interface mmwlan_boot() adds blocked channel list changes, so a band change needed a shutdown
    ${CMAKE_CURRENT_SOURCE_DIR}/mmiot/morselib-boot-retune.patch
    # an AP reported no RSSI or rate stats for its stations, and neither side kept the noise floor
    ${CMAKE_CURRENT_SOURCE_DIR}/mmiot/morselib-link-stats.patch
    # TX aggregation took its window from the reverse BA session, so a one-way flood got 0 and sent single frames
    ${CMAKE_CURRENT_SOURCE_DIR}/mmiot/morselib-ba-tx-window.patch
    # HaLow's linkoutput waited up to 1 s for flow control under the lwIP core lock, stalling Wi-Fi and the tunnel
    ${CMAKE_CURRENT_SOURCE_DIR}/mmiot/morselib-netif-no-wait.patch
    # rc stats count every attempt, so HaLow loss counts each unicast data frame's final status
    ${CMAKE_CURRENT_SOURCE_DIR}/mmiot/morselib-tx-data-loss.patch
    # the tunnel filled the TX pool to its limit under overload, so heartbeats were refused and the link flapped
    ${CMAKE_CURRENT_SOURCE_DIR}/mmiot/morselib-pktmem-held.patch
    # one replay counter for all TIDs dropped reordered tunnel frames whenever a TID 7 heartbeat passed them
    ${CMAKE_CURRENT_SOURCE_DIR}/mmiot/morselib-tid-replay.patch
    # the 2026-12-03 TX status stalls no longer show on the bench, so these counters watch for them at range
    ${CMAKE_CURRENT_SOURCE_DIR}/mmiot/morselib-tx-status-gaps.patch
)
foreach(MORSELIB_PATCH IN LISTS MORSELIB_PATCHES)
    execute_process(COMMAND git apply --reverse --check ${MORSELIB_PATCH}
        WORKING_DIRECTORY ${MMIOT_ROOT}/.. RESULT_VARIABLE MORSELIB_PATCH_MISSING OUTPUT_QUIET ERROR_QUIET)
    if(NOT MORSELIB_PATCH_MISSING EQUAL 0)
        execute_process(COMMAND git apply ${MORSELIB_PATCH}
            WORKING_DIRECTORY ${MMIOT_ROOT}/.. RESULT_VARIABLE MORSELIB_PATCH_FAILED)
        if(NOT MORSELIB_PATCH_FAILED EQUAL 0)
            message(FATAL_ERROR "could not apply ${MORSELIB_PATCH} to the SDK")
        endif()
        message("Applied ${MORSELIB_PATCH}")
    endif()
endforeach()
# reapply on submodule reset
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${MORSELIB_PATCHES}
    ${MMIOT_ROOT}/morselib/src/umac/datapath/umac_datapath.c
    ${MMIOT_ROOT}/morselib/src/umac/datapath/umac_datapath_ap.c
    ${MMIOT_ROOT}/morselib/include/mmwlan_stats.h
    ${MMIOT_ROOT}/morselib/src/umac/interface/umac_interface.c
    ${MMIOT_ROOT}/morselib/src/umac/scan/hw_scan.c
    ${MMIOT_ROOT}/morselib/src/umac/umac.c
    ${MMIOT_ROOT}/morselib/src/umac/umac_mmdrv_shim.c
    ${MMIOT_ROOT}/morselib/src/umac/ba/umac_ba.c
    ${MMIOT_ROOT}/morselib/src/umac/ba/umac_ba.h
    ${MMIOT_ROOT}/morselib/src/umac/connection/umac_connection.c
    ${MMIOT_ROOT}/morselib/src/umac/keys/umac_keys.h
    ${MMIOT_ROOT}/morselib/src/driver/morse_driver/skbq.c
    ${MMIOT_ROOT}/src/mmpktmem/mmpktmem_heap.c)

# Replaced by mmosal_shim_libc_stubs.c and the SDK heap, which adds the realloc mmosal needs
set_source_files_properties(
    ${CMAKE_CURRENT_SOURCE_DIR}/Core/Src/syscalls.c
    ${CMAKE_CURRENT_SOURCE_DIR}/Core/Src/sysmem.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../Middlewares/Third_Party/FreeRTOS/Source/portable/MemMang/heap_5.c
    PROPERTIES HEADER_FILE_ONLY TRUE
)

target_sources(${CMAKE_PROJECT_NAME} PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/mmiot/mmhal_app.c
    ${CMAKE_CURRENT_SOURCE_DIR}/mmiot/mmhal_os.c
    ${CMAKE_CURRENT_SOURCE_DIR}/mmiot/mmhal_wlan.c
    ${CMAKE_CURRENT_SOURCE_DIR}/mmiot/libc_file_stubs.c
    ${MMIOT_SHIMS}/mm_logging.c
    ${MMIOT_SHIMS}/mmhal_core.c
    ${MMIOT_SHIMS}/mmhal_wlan_binaries.c
    ${MMIOT_SHIMS}/mmosal_shim_alloc.c
    ${MMIOT_SHIMS}/mmosal_shim_freertos.c
    ${MMIOT_SHIMS}/mmosal_shim_libc_stubs.c
    ${MMIOT_ROOT}/src/freertos/mmiot/heap_5_mm.c
    ${MMIOT_ROOT}/src/mmutils/mmutils_wlan.c
    ${MMIOT_ROOT}/src/mmutils/mmbuf.c
    ${MMIOT_ROOT}/src/mmutils/mmcrc.c
    ${MMIOT_ROOT}/src/mmpktmem/mmpktmem_heap.c
    ${CMAKE_CURRENT_BINARY_DIR}/${MMIOT_FW_MBIN}.o
    ${CMAKE_CURRENT_BINARY_DIR}/${MMIOT_BCF_MBIN}.o
)

# Cube's paths arrive later through stm32cubemx
# without this the SDK's FreeRTOSConfig.h shadows the one the kernel builds with
target_include_directories(${CMAKE_PROJECT_NAME} BEFORE PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Core/Inc)
target_include_directories(${CMAKE_PROJECT_NAME} PRIVATE
    ${MMIOT_ROOT}/morselib/include
    ${MMIOT_SHIMS}
    ${MMIOT_ROOT}/src/freertos/mmiot/include
    ${MMIOT_ROOT}/src/mmutils
    ${MMIOT_ROOT}/src/mmpktmem
)

target_compile_definitions(${CMAKE_PROJECT_NAME} PRIVATE
    MMHAL_CHIP_TYPE=mmhal_mm6108
    EXCLUDE_MMCONFIG
    INCLUDE_BCF_FILE_IN_APPLICATION
    # each block holds a frame until the chip reports TX status
    # 20 left the pool full with the radio underfed, and 40 still sat paused through a flood
    MMPKTMEM_TX_POOL_N_BLOCKS=64
    # room for a full reorder window plus what lwIP has not consumed yet
    MMPKTMEM_RX_POOL_N_BLOCKS=48
    # a flood filled the data pool, so ADDBA responses failed to send
    MMPKTMEM_TX_MGMT_POOL_N_BLOCKS=4
    # mmutils.h, included by mmlog.h, mmipal.h and lwipopts.h since SDK 2.14
    # calls POSIX strnlen, which strict C++ hides
    $<$<COMPILE_LANGUAGE:CXX>:_POSIX_C_SOURCE=200809L>
)

# Built from source as the SDK does by default, libmorse.a deprecated
file(GLOB_RECURSE MORSELIB_SRCS ${MMIOT_ROOT}/morselib/src/*.c ${MMIOT_ROOT}/morselib/mmrc/*.c)

set(HOSTAP_DIR ${MMIOT_ROOT}/src/hostap)
set(HOSTAP_SRCS
    crypto_mbedtls_mm.c drivers_morse.c morse_stubs.c os_mmosal.c
    src/common/dragonfly.c src/common/hw_features_common.c src/common/ieee802_11_common.c
    src/common/ptksa_cache.c src/common/sae.c src/common/wpa_common.c
    src/crypto/aes-ctr.c src/crypto/aes-siv.c src/crypto/aes-unwrap.c src/crypto/dh_groups.c
    src/crypto/sha256-kdf.c src/crypto/sha384-kdf.c src/crypto/sha512-kdf.c src/crypto/tls_none.c
    src/drivers/driver_common.c src/eap_common/eap_common.c src/eap_peer/eap.c src/eap_peer/eap_methods.c
    src/eapol_supp/eapol_supp_sm.c src/rsn_supp/pmksa_cache.c src/rsn_supp/preauth.c src/rsn_supp/wpa.c
    src/rsn_supp/wpa_ie.c src/utils/bitfield.c src/utils/common.c src/utils/crc32.c src/utils/wpa_debug.c
    src/utils/wpabuf.c
    wpa_supplicant/autoscan.c wpa_supplicant/autoscan_exponential.c wpa_supplicant/bgscan.c
    wpa_supplicant/bgscan_simple.c wpa_supplicant/bss.c wpa_supplicant/bssid_ignore.c wpa_supplicant/config.c
    wpa_supplicant/eap_register.c wpa_supplicant/events.c wpa_supplicant/notify.c wpa_supplicant/op_classes.c
    wpa_supplicant/scan.c wpa_supplicant/sme.c wpa_supplicant/wmm_ac.c wpa_supplicant/wnm_sta.c
    wpa_supplicant/wpas_glue.c wpa_supplicant/wpa_supplicant.c
)
# The SDK's BUILD_SUPPLICANT_WITH_AP set
list(APPEND HOSTAP_SRCS
    src/ap/ap_config.c src/ap/ap_drv_ops.c src/ap/ap_list.c src/ap/ap_mlme.c src/ap/authsrv.c src/ap/beacon.c
    src/ap/bss_load.c src/ap/comeback_token.c src/ap/dfs.c src/ap/drv_callbacks.c src/ap/eap_user_db.c
    src/ap/hostapd.c src/ap/hw_features.c src/ap/ieee802_11.c src/ap/ieee802_11_auth.c src/ap/ieee802_11_ht.c
    src/ap/ieee802_11_s1g.c src/ap/ieee802_11_shared.c src/ap/ieee802_1x.c src/ap/neighbor_db.c
    src/ap/pmksa_cache_auth.c src/ap/rrm.c src/ap/sta_info.c src/ap/tkip_countermeasures.c src/ap/utils.c
    src/ap/wmm.c src/ap/wpa_auth.c src/ap/wpa_auth_glue.c src/ap/wpa_auth_ie.c
    src/eap_server/eap_server.c src/eap_server/eap_server_methods.c src/eapol_auth/eapol_auth_sm.c
    src/pasn/pasn_responder.c wpa_supplicant/ap.c
)
target_compile_definitions(${CMAKE_PROJECT_NAME} PRIVATE CONFIG_AP=1 NEED_AP_MLME=1)
list(TRANSFORM HOSTAP_SRCS PREPEND ${HOSTAP_DIR}/)

# The SDK's mbedtls.mk list minus TLS, X.509 and the lwIP socket shim, which the supplicant never calls
set(MBEDTLS_SRCS
    aes.c aria.c asn1parse.c asn1write.c base64.c bignum.c bignum_core.c bignum_mod.c bignum_mod_raw.c camellia.c
    ccm.c chacha20.c chachapoly.c cipher.c cipher_wrap.c cmac.c constant_time.c ctr_drbg.c des.c dhm.c ecdh.c
    ecdsa.c ecjpake.c ecp.c ecp_curves.c entropy.c entropy_poll.c gcm.c hkdf.c hmac_drbg.c mbedtls_platform.c
    md.c md5.c nist_kw.c oid.c pk.c pk_ecc.c pk_wrap.c pkcs5.c platform.c platform_util.c poly1305.c ripemd160.c
    rsa.c rsa_alt_helpers.c sha1.c sha256.c sha512.c
)
list(TRANSFORM MBEDTLS_SRCS PREPEND ${MMIOT_ROOT}/src/mbedtls/library/)

target_sources(${CMAKE_PROJECT_NAME} PRIVATE ${MORSELIB_SRCS} ${HOSTAP_SRCS} ${MBEDTLS_SRCS})

target_include_directories(${CMAKE_PROJECT_NAME} PRIVATE
    ${MMIOT_ROOT}/morselib/src
    ${MMIOT_ROOT}/morselib/src/internal
    ${MMIOT_ROOT}/morselib/src/umac/rc/mmrc_osal
    ${MMIOT_ROOT}/morselib/mmrc/src/core
    ${HOSTAP_DIR}
    ${HOSTAP_DIR}/src
    ${HOSTAP_DIR}/src/common
    ${HOSTAP_DIR}/src/crypto
    ${HOSTAP_DIR}/src/utils
    ${HOSTAP_DIR}/wpa_supplicant
    ${MMIOT_ROOT}/src/mbedtls/include
    # morselib reaches hostap headers as hostap/...
    ${MMIOT_ROOT}/src
)

# Same supplicant configuration as the SDK's wpa_supplicant.mk, which warns it is the only tested one
target_compile_definitions(${CMAKE_PROJECT_NAME} PRIVATE
    IEEE8021X_EAPOL=1 CONFIG_SME=1 CONFIG_SAE=1 CONFIG_OWE=1 CONFIG_ECC=1
    CONFIG_SHA256=1 CONFIG_SHA384=1 CONFIG_SHA512=1 CONFIG_FIPS=1
    CONFIG_NO_ACCOUNTING=1 CONFIG_NO_BSS_TRANS_MGMT=1 CONFIG_NO_CONFIG_BLOBS=1 CONFIG_NO_CONFIG_WRITE=1
    CONFIG_NO_RADIUS=1 CONFIG_NO_RANDOM_POOL=1 CONFIG_NO_RC4=1 CONFIG_NO_ROBUST_AV=1 CONFIG_NO_RRM=1
    CONFIG_NO_VLAN=1 CONFIG_NO_WPA_MSG=1 CONFIG_NO_STDOUT_DEBUG=1
    CONFIG_WNM=1 CONFIG_IEEE80211AH=1 CONFIG_DRIVER_NL80211_MORSE=1 CONFIG_S1G_TWT=1
    CONFIG_BGSCAN=1 CONFIG_BGSCAN_SIMPLE=1 CONFIG_AUTOSCAN=1 CONFIG_AUTOSCAN_EXPONENTIAL=1
    CONFIG_OPENSSL_INTERNAL_AES_WRAP=1 OS_NO_C_LIB_DEFINES=1 MM_IOT MM_IOT_DPP_HEADER=1
    MAX_NUM_MLD_LINKS=1 MAX_NUM_MLO_LINKS=1 WPA_SUPPLICANT_CLEANUP_INTERVAL=120
    # The AP example's board hookups for mbedTLS heap, entropy and time, which mbedTLS cannot build without
    MBEDTLS_CONFIG_FILE="${MMIOT_ROOT}/../examples/ap_mode/src/mbedtls_config.h"
)

set(MORSELIB_OPT "-Os" CACHE STRING "Optimization level for morselib alone, which changes link throughput")
set_source_files_properties(${MORSELIB_SRCS} PROPERTIES COMPILE_OPTIONS "${MORSELIB_OPT}")
# the host's response time bounds HaLow throughput, so the per-frame path gets -O2 where bank 1 has room for it
file(GLOB_RECURSE MORSELIB_HOT_SRCS ${MMIOT_ROOT}/morselib/src/driver/*.c ${MMIOT_ROOT}/morselib/src/umac/datapath/*.c)
set_source_files_properties(${MORSELIB_HOT_SRCS} PROPERTIES COMPILE_OPTIONS "-O2")
set(HOSTAP_COMPILE_OPTIONS
    -Os
    -Wno-unused-but-set-variable
    -Wno-unused-function
    -Wno-unused-parameter
    -Wno-unused-variable
    -Wno-format
    -Wno-maybe-uninitialized
    -Wno-dangling-else
    -Wno-type-limits
    -Wno-sign-compare
    -Wno-parentheses
    -Wno-packed-not-aligned
    -Wno-misleading-indentation
)
set_source_files_properties(${HOSTAP_SRCS} PROPERTIES COMPILE_OPTIONS "${HOSTAP_COMPILE_OPTIONS}")
set(MBEDTLS_COMPILE_OPTIONS
    -Os
    -Wno-sign-compare
    -Wno-unused-but-set-variable
)
set_source_files_properties(${MBEDTLS_SRCS} PROPERTIES COMPILE_OPTIONS "${MBEDTLS_COMPILE_OPTIONS}")

# objcopy names the symbols after the file, so derive them to keep the file variables swappable
string(MAKE_C_IDENTIFIER ${MMIOT_FW_MBIN} MMIOT_FW_SYM)
string(MAKE_C_IDENTIFIER ${MMIOT_BCF_MBIN} MMIOT_BCF_SYM)

# Same objcopy rules as the SDK's morsefirmware.mk
add_custom_command(
    OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/${MMIOT_FW_MBIN}.o
    COMMAND ${CMAKE_OBJCOPY} -I binary -O elf32-littlearm -B arm
        ${MMIOT_FW_MBIN} ${CMAKE_CURRENT_BINARY_DIR}/${MMIOT_FW_MBIN}.o
        --redefine-sym _binary_${MMIOT_FW_SYM}_start=firmware_binary_start
        --redefine-sym _binary_${MMIOT_FW_SYM}_end=firmware_binary_end
        --rename-section .data=.rodata._fw_mbin,contents,alloc,load,readonly,data
        --set-section-alignment .data=4
    WORKING_DIRECTORY ${MMIOT_FW}
    DEPENDS ${MMIOT_FW}/${MMIOT_FW_MBIN}
)

add_custom_command(
    OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/${MMIOT_BCF_MBIN}.o
    COMMAND ${CMAKE_OBJCOPY} -I binary -O elf32-littlearm -B arm
        ${MMIOT_BCF_MBIN} ${CMAKE_CURRENT_BINARY_DIR}/${MMIOT_BCF_MBIN}.o
        --redefine-sym _binary_${MMIOT_BCF_SYM}_start=bcf_binary_start
        --redefine-sym _binary_${MMIOT_BCF_SYM}_end=bcf_binary_end
        --rename-section .data=.rodata,contents,alloc,load,readonly,data
        --set-section-alignment .data=4
    WORKING_DIRECTORY ${MMIOT_BCF_DIR}
    DEPENDS ${MMIOT_BCF_DIR}/${MMIOT_BCF_MBIN}
)

file(GLOB MMIOT_LWIP_SRCS
    ${MMIOT_ROOT}/src/lwip/src/core/*.c
    ${MMIOT_ROOT}/src/lwip/src/core/ipv4/*.c
)
# netconn and netifapi for the Wi-Fi glue in wifi.cmake, which builds sockets.c itself
list(APPEND MMIOT_LWIP_SRCS
    ${MMIOT_ROOT}/src/lwip/src/api/tcpip.c
    ${MMIOT_ROOT}/src/lwip/src/api/api_lib.c
    ${MMIOT_ROOT}/src/lwip/src/api/api_msg.c
    ${MMIOT_ROOT}/src/lwip/src/api/err.c
    ${MMIOT_ROOT}/src/lwip/src/api/netbuf.c
    ${MMIOT_ROOT}/src/lwip/src/api/netifapi.c
)

target_sources(${CMAKE_PROJECT_NAME} PRIVATE
    ${MMIOT_LWIP_SRCS}
    ${MMIOT_ROOT}/src/lwip/src/netif/ethernet.c
    ${MMIOT_ROOT}/src/lwip/port/arch/sys_arch.c
    ${MMIOT_ROOT}/src/mmipal/lwip/mmipal_lwip.c
    ${MMIOT_ROOT}/src/mmipal/lwip/mmnetif.c
    ${MMIOT_ROOT}/src/mmping/mmping_lwip.c
)

target_include_directories(${CMAKE_PROJECT_NAME} PRIVATE
    ${MMIOT_ROOT}/src/lwip/src/include
    ${MMIOT_ROOT}/src/lwip/src/include/compat/posix
    ${MMIOT_ROOT}/src/lwip/port
    ${MMIOT_ROOT}/src/mmipal
    ${MMIOT_ROOT}/src/mmipal/lwip
    ${MMIOT_ROOT}/src/mmping
)

target_compile_definitions(${CMAKE_PROJECT_NAME} PRIVATE
    LWIP_IPV4=1
    LWIP_IPV6=0
    # plain periodic timers cost nothing with power save off
    MORSE_LWIP_TIMERS_ON_DEMAND=0
)

# -Os to save flash, bank 1 is nearly full
set_source_files_properties(${MMIOT_LWIP_SRCS} PROPERTIES COMPILE_OPTIONS "-Os;-Wno-unused-parameter")
