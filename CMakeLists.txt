cmake_minimum_required(VERSION 3.16)
project(TetherPLC C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Debug)
endif()

add_compile_options(-Wall -Wextra)

include_directories(${CMAKE_SOURCE_DIR}/include)

set(TETHER_DIR "${CMAKE_SOURCE_DIR}/Tether" CACHE PATH
    "Tether source checkout (reusable automation/io/EtherCAT libraries)")
set(TETHER_BUILD_DIR "${TETHER_DIR}/build" CACHE PATH
    "Tether build tree")

enable_testing()

# ------------------------------------------------------------------ #
# Image library (SHM process image, both roles)
# ------------------------------------------------------------------ #
add_library(tplc_image STATIC runtime/image/tplc_image.c)
target_link_libraries(tplc_image PUBLIC rt)

# ------------------------------------------------------------------ #
# Host library (module loader + program + scheduler + services)
# ------------------------------------------------------------------ #
add_library(tplc_host STATIC
  runtime/host/src/Module.cpp
  runtime/host/src/EmbeddedPackage.cpp
  runtime/host/src/ElfScan.cpp
  runtime/host/src/Sandbox.cpp
  runtime/host/src/AuditLog.cpp
  runtime/host/src/Program.cpp
  runtime/host/src/Scheduler.cpp
  runtime/host/src/RetainStore.cpp
  runtime/host/src/HostServices.cpp
  runtime/host/src/NetService.cpp
  runtime/host/src/NetShimService.cpp
  runtime/host/src/SerialService.cpp
  runtime/host/src/AdsService.cpp
  runtime/host/src/RtmonService.cpp
  runtime/host/src/ModbusService.cpp
  runtime/host/src/ModbusShimService.cpp
  runtime/host/src/SacnService.cpp
  runtime/host/src/BacnetService.cpp
  runtime/host/src/PjlinkService.cpp
  runtime/host/src/S7Service.cpp
  runtime/host/src/S5Service.cpp
  runtime/host/src/FtpService.cpp
  runtime/host/src/HttpService.cpp
  runtime/host/src/SmtpService.cpp
  runtime/host/src/Iec870Service.cpp
  runtime/host/src/MotionService.cpp
  runtime/host/src/MotionIoService.cpp
  runtime/host/src/NciIoService.cpp
  runtime/host/src/FifoService.cpp
  runtime/host/src/FifoIoService.cpp
  runtime/host/src/KinService.cpp
  runtime/host/src/KinIoService.cpp
  runtime/host/src/McGroupService.cpp
  runtime/host/src/CamService.cpp
  runtime/host/src/PathService.cpp
  runtime/host/src/EcSyncService.cpp
  runtime/host/src/EcDiagService.cpp
  runtime/host/src/CanopenService.cpp
  runtime/host/src/IoLinkService.cpp
  runtime/host/src/ProfinetService.cpp
  runtime/host/src/SoeService.cpp
  runtime/host/src/VoeService.cpp
  runtime/host/src/EoeService.cpp
  runtime/host/src/AoeService.cpp
  runtime/host/src/OpcUaService.cpp
  runtime/host/src/OpcUaShimService.cpp
  runtime/host/src/EipService.cpp
  runtime/host/src/Iec61850Service.cpp
  runtime/host/src/Iec61850ShimService.cpp
  runtime/host/src/MqttService.cpp
  runtime/host/src/MqttShimService.cpp
  runtime/host/src/OcppService.cpp
  runtime/host/src/Aes70Service.cpp
  runtime/host/src/DmxService.cpp
  runtime/host/src/EnoceanService.cpp
  runtime/host/src/GenibusService.cpp
  runtime/host/src/MpbusService.cpp
  runtime/host/src/DynmemService.cpp
  runtime/host/src/EventlogService.cpp
  runtime/host/src/DbService.cpp
  runtime/host/src/XmlsrvService.cpp
  runtime/host/src/SymService.cpp
  runtime/host/src/MbusService.cpp
  runtime/host/src/CtlServer.cpp)
target_include_directories(tplc_host PUBLIC runtime/host/include)
target_link_libraries(tplc_host PUBLIC tplc_image dl)
target_include_directories(tplc_host PRIVATE
  ${TETHER_DIR}/include ${TETHER_DIR}/include/tether)
if(EXISTS "${TETHER_BUILD_DIR}/lib/libtether_automation_shared.so")
  target_link_libraries(tplc_host PUBLIC
    ${TETHER_BUILD_DIR}/lib/libtether_automation_shared.so)
else()
  message(FATAL_ERROR
    "tplc_host requires Tether's automation library; build it with: "
    "cmake -S ${TETHER_DIR} -B ${TETHER_BUILD_DIR} && "
    "cmake --build ${TETHER_BUILD_DIR} --target tether_automation_shared -j8")
endif()
set_source_files_properties(
  runtime/host/src/SerialService.cpp
  runtime/host/src/ModbusService.cpp
  runtime/host/src/MbusService.cpp
  runtime/host/src/GenibusService.cpp
  runtime/host/src/EnoceanService.cpp
  runtime/host/src/MpbusService.cpp
  runtime/host/src/DmxService.cpp
  PROPERTIES COMPILE_OPTIONS "-std=c++23")

# tplc-db SQLite service: optional — without sqlite3 dev files the
# service compiles inert and db ops return TPLC_DB_E_* errors.
find_library(TPLC_SQLITE3_LIBRARY NAMES sqlite3)
find_path(TPLC_SQLITE3_INCLUDE_DIR NAMES sqlite3.h)
if(TPLC_SQLITE3_LIBRARY AND TPLC_SQLITE3_INCLUDE_DIR)
  target_compile_definitions(tplc_host PRIVATE TPLC_HAVE_SQLITE3)
  target_include_directories(tplc_host PRIVATE ${TPLC_SQLITE3_INCLUDE_DIR})
  target_link_libraries(tplc_host PUBLIC ${TPLC_SQLITE3_LIBRARY})
  message(STATUS "tplc_host: tplc-db via sqlite3")
else()
  message(STATUS "tplc_host: no sqlite3 — tplc-db inactive")
endif()

# ------------------------------------------------------------------ #
# Package library (.tplc C++ reader)
# ------------------------------------------------------------------ #
add_library(tplc_pkg STATIC
  runtime/pkg/src/Package.cpp
  runtime/pkg/src/HiddenState.cpp
  runtime/pkg/src/Signature.cpp)
target_include_directories(tplc_pkg PUBLIC
  runtime/pkg/include runtime/host/include)

# ed25519 verification backend (doc 15 §4.1): optional — without it
# "require*"-policies fail closed on signed packages
find_library(TPLC_SODIUM_LIBSODIUM sodium)
if(TPLC_SODIUM_LIBSODIUM)
  target_compile_definitions(tplc_pkg PRIVATE TPLC_HAVE_SODIUM)
  target_link_libraries(tplc_pkg PUBLIC ${TPLC_SODIUM_LIBSODIUM})
  message(STATUS "tplc_pkg: signature verification via libsodium")
else()
  message(STATUS "tplc_pkg: no libsodium — signature policies fail closed")
endif()

# process sandbox syscall filter (doc 15 §3): optional — without
# libseccomp only rlimits apply
find_library(TPLC_SECCOMP_LIBSECCOMP seccomp)
if(TPLC_SECCOMP_LIBSECCOMP)
  target_compile_definitions(tplc_host PRIVATE TPLC_HAVE_SECCOMP)
  target_link_libraries(tplc_host PUBLIC ${TPLC_SECCOMP_LIBSECCOMP})
  message(STATUS "tplc_host: seccomp sandbox via libseccomp")
else()
  message(STATUS "tplc_host: no libseccomp — sandbox rlimits only")
endif()

# OPC UA client service (tplc-opcua, C7): optional — without
# libopen62541 the service compiles inert and getService("tplc-opcua")
# returns nullptr.  -DTPLC_ENABLE_OPCUA=OFF forces it off.
option(TPLC_ENABLE_OPCUA
  "Enable the tplc-opcua OPC UA client service (needs libopen62541-dev)" ON)
if(TPLC_ENABLE_OPCUA)
  find_path(TPLC_OPEN62541_INCLUDE_DIR NAMES open62541/client.h)
  find_library(TPLC_OPEN62541_LIBRARY NAMES open62541)
  if(TPLC_OPEN62541_INCLUDE_DIR AND TPLC_OPEN62541_LIBRARY)
    target_compile_definitions(tplc_host PRIVATE TPLC_HAVE_OPCUA)
    target_include_directories(tplc_host PRIVATE ${TPLC_OPEN62541_INCLUDE_DIR})
    target_link_libraries(tplc_host PUBLIC ${TPLC_OPEN62541_LIBRARY})
    message(STATUS "tplc_host: OPC UA client via libopen62541")
  else()
    message(STATUS "tplc_host: no libopen62541 — tplc-opcua inactive")
  endif()
endif()

# IEC 61850 MMS client service (tplc-iec61850, C7): optional — without
# libiec61850 the service compiles inert and getService("tplc-iec61850")
# returns nullptr.  -DTPLC_ENABLE_IEC61850=OFF forces it off.  The
# library is auto-downloaded and built like the other optional deps.
option(TPLC_ENABLE_IEC61850
  "Enable the tplc-iec61850 IEC 61850 MMS client service (libiec61850)" ON)
if(TPLC_ENABLE_IEC61850)
  find_library(TPLC_IEC61850_LIBRARY NAMES iec61850)
  find_path(TPLC_IEC61850_INCLUDE_DIR NAMES iec61850_client.h)
  if(NOT TPLC_IEC61850_LIBRARY OR NOT TPLC_IEC61850_INCLUDE_DIR)
    # not installed — auto-download and build it
    include(FetchContent)
    FetchContent_Declare(libiec61850
      GIT_REPOSITORY https://github.com/mz-automation/libiec61850.git
      GIT_TAG        v1.5.3
      GIT_SHALLOW    TRUE)
    set(BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(BUILD_TESTS OFF CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(libiec61850)
    if(TARGET iec61850)
      set(TPLC_IEC61850_BUILT TRUE)
      message(STATUS "tplc_host: IEC 61850 client via fetched libiec61850")
    endif()
  else()
    set(TPLC_IEC61850_BUILT TRUE)
    message(STATUS "tplc_host: IEC 61850 client via system libiec61850")
  endif()
  if(TPLC_IEC61850_BUILT)
    # IEC 61850 remains an out-of-process helper integration for now.
    # The host object compiles inert; libiec61850 links only into
    # tplc-mmsd/test fixtures, not into monolithic runtime artifacts.
    set(TPLC_IEC61850_INCDIRS
      ${libiec61850_SOURCE_DIR}/src/iec61850/inc
      ${libiec61850_SOURCE_DIR}/src/mms/inc
      ${libiec61850_SOURCE_DIR}/src/common/inc
      ${libiec61850_SOURCE_DIR}/src/logging
      ${libiec61850_SOURCE_DIR}/hal/inc)
    target_include_directories(tplc_host PRIVATE ${TPLC_IEC61850_INCDIRS})
    if(TPLC_IEC61850_INCLUDE_DIR)
      target_include_directories(tplc_host PRIVATE ${TPLC_IEC61850_INCLUDE_DIR})
    endif()
    # the fake IED server for the e2e reuses the same library
    add_executable(iec61850_ied_fake tests/compat/iec61850_ied_fake.cpp)
    target_link_libraries(iec61850_ied_fake PRIVATE iec61850)
    target_include_directories(iec61850_ied_fake PRIVATE ${TPLC_IEC61850_INCDIRS})
    set(TPLC_IEC61850_FAKE_TARGET iec61850_ied_fake)
  else()
    message(STATUS "tplc_host: no libiec61850 — tplc-iec61850 inactive")
  endif()
endif()

# MQTT client service (tplc-mqtt, C7): optional — without
# libpaho-mqtt3c the service compiles inert and getService("tplc-mqtt")
# returns nullptr.  -DTPLC_ENABLE_MQTT=OFF forces it off.
option(TPLC_ENABLE_MQTT
  "Enable the tplc-mqtt MQTT client service (libpaho-mqtt3c)" ON)
if(TPLC_ENABLE_MQTT)
  find_library(TPLC_PAHO_LIBRARY NAMES paho-mqtt3c paho-mqtt3cs)
  find_path(TPLC_PAHO_INCLUDE_DIR NAMES MQTTClient.h)
  if(NOT TPLC_PAHO_LIBRARY OR NOT TPLC_PAHO_INCLUDE_DIR)
    # not installed — auto-download and build paho.mqtt.c
    include(FetchContent)
    FetchContent_Declare(pahomqttc
      GIT_REPOSITORY https://github.com/eclipse/paho.mqtt.c.git
      GIT_TAG        v1.3.14
      GIT_SHALLOW    TRUE)
    set(PAHO_ENABLE_TESTING OFF CACHE BOOL "" FORCE)
    set(PAHO_BUILD_STATIC   ON  CACHE BOOL "" FORCE)
    set(PAHO_BUILD_SAMPLES  OFF CACHE BOOL "" FORCE)
    # TLS needs OpenSSL — disable for cross builds that lack a target
    # sysroot with OpenSSL (e.g. the aarch64 CI lane)
    if(CMAKE_CROSSCOMPILING)
      set(_tplc_mqtt_tls_default OFF)
    else()
      set(_tplc_mqtt_tls_default ON)
    endif()
    option(TPLC_MQTT_TLS "Enable TLS (OpenSSL) in the fetched paho.mqtt.c"
      ${_tplc_mqtt_tls_default})
    set(PAHO_WITH_SSL ${TPLC_MQTT_TLS} CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(pahomqttc)
    # prefer the SSL-enabled static lib (paho-mqtt3cs-static) when
    # PAHO_WITH_SSL built it; fall back to the plain variants
    if(TARGET paho-mqtt3cs-static)
      set(TPLC_PAHO_BUILT TRUE)
      set(TPLC_PAHO_FROM_FETCH TRUE)
      message(STATUS "tplc_host: MQTT client via fetched paho.mqtt.c (TLS)")
    elseif(TARGET paho-mqtt3c-static OR TARGET paho-mqtt3c)
      set(TPLC_PAHO_BUILT TRUE)
      set(TPLC_PAHO_FROM_FETCH TRUE)
      message(STATUS "tplc_host: MQTT client via fetched paho.mqtt.c")
    endif()
  else()
    set(TPLC_PAHO_BUILT TRUE)
    message(STATUS "tplc_host: MQTT client via system libpaho-mqtt3c")
  endif()
  if(TPLC_PAHO_BUILT)
    target_compile_definitions(tplc_host PRIVATE TPLC_HAVE_MQTT)
    if(TARGET paho-mqtt3cs-static)
      target_link_libraries(tplc_host PUBLIC paho-mqtt3cs-static)
    elseif(TARGET paho-mqtt3c-static)
      target_link_libraries(tplc_host PUBLIC paho-mqtt3c-static)
    elseif(TARGET paho-mqtt3c)
      target_link_libraries(tplc_host PUBLIC paho-mqtt3c)
    else()
      target_link_libraries(tplc_host PUBLIC ${TPLC_PAHO_LIBRARY})
    endif()
    target_include_directories(tplc_host PRIVATE
      ${pahomqttc_SOURCE_DIR}/src)
    if(TPLC_PAHO_INCLUDE_DIR)
      target_include_directories(tplc_host PRIVATE ${TPLC_PAHO_INCLUDE_DIR})
    endif()
  else()
    message(STATUS "tplc_host: no libpaho-mqtt3c — tplc-mqtt inactive")
  endif()
endif()

# SMTP client service (tplc-smtp): libcurl-backed.  Without libcurl
# the service compiles inert and getService("tplc-smtp") returns
# nullptr — same pattern as tplc-mqtt.  -DTPLC_ENABLE_SMTP=OFF
# forces it off.
option(TPLC_ENABLE_SMTP
  "Enable the tplc-smtp SMTP client service (libcurl)" ON)
if(TPLC_ENABLE_SMTP)
  find_package(CURL QUIET)
  if(CURL_FOUND)
    target_compile_definitions(tplc_host PRIVATE TPLC_SMTP_CURL TPLC_FTP_CURL)
    target_link_libraries(tplc_host PUBLIC CURL::libcurl)
    message(STATUS "tplc_host: SMTP+FTP clients via libcurl ${CURL_VERSION_STRING}")
  else()
    message(STATUS "tplc_host: no libcurl — tplc-smtp inactive")
  endif()
endif()

# ------------------------------------------------------------------ #
# Runtime binary
# ------------------------------------------------------------------ #
set(_ec_pump_ok FALSE)
if(TETHER_DIR AND IS_DIRECTORY "${TETHER_DIR}/examples/common" AND
   EXISTS "${TETHER_BUILD_DIR}/include/tether/TetherConfig.hpp" AND
   EXISTS "${TETHER_BUILD_DIR}/lib/libtether_ethercat_master_shared.so")
  set(_ec_pump_ok TRUE)
endif()

# tplc-netd — out-of-sandbox network helper process (libcurl).
# Spawned by tether-plc/-sim before installSandbox; speaks the
# framed netd_proto.h ABI over a socketpair.  Built whenever
# libcurl is available; the runtime degrades gracefully without it.
if(TPLC_ENABLE_SMTP AND CURL_FOUND)
  add_executable(tplc-netd runtime/netd/netd_main.cpp)
  target_include_directories(tplc-netd PRIVATE ${CMAKE_SOURCE_DIR}/runtime/netd
    ${TETHER_DIR}/include)
  target_link_libraries(tplc-netd PRIVATE CURL::libcurl)
  target_compile_features(tplc-netd PRIVATE cxx_std_20)
endif()

# tplc-mqttd — out-of-sandbox MQTT helper process.  Links the same
# MqttService implementation the legacy in-process registration
# uses; frames in mqttd_proto.h are a pure RPC mirror of the vtable,
# so broker-facing behavior is identical — only the process
# boundary moves.  Built whenever libpaho is available.
if(TPLC_ENABLE_MQTT AND TPLC_PAHO_BUILT)
  add_executable(tplc-mqttd runtime/mqttd/mqttd_main.cpp
    runtime/host/src/MqttService.cpp)
  target_include_directories(tplc-mqttd PRIVATE
    ${CMAKE_SOURCE_DIR}/runtime/mqttd
    ${CMAKE_SOURCE_DIR}/runtime/host/include
    ${CMAKE_SOURCE_DIR}/include)
  target_compile_definitions(tplc-mqttd PRIVATE TPLC_HAVE_MQTT)
  target_compile_features(tplc-mqttd PRIVATE cxx_std_20)
  if(TARGET paho-mqtt3cs-static)
    target_link_libraries(tplc-mqttd PRIVATE paho-mqtt3cs-static)
  elseif(TARGET paho-mqtt3c-static)
    target_link_libraries(tplc-mqttd PRIVATE paho-mqtt3c-static)
  elseif(TARGET paho-mqtt3c)
    target_link_libraries(tplc-mqttd PRIVATE paho-mqtt3c)
  else()
    target_link_libraries(tplc-mqttd PRIVATE ${TPLC_PAHO_LIBRARY})
  endif()
  target_include_directories(tplc-mqttd PRIVATE
    ${pahomqttc_SOURCE_DIR}/src)
  if(TPLC_PAHO_INCLUDE_DIR)
    target_include_directories(tplc-mqttd PRIVATE ${TPLC_PAHO_INCLUDE_DIR})
  endif()
  target_link_libraries(tplc-mqttd PRIVATE pthread)
endif()

# tplc-modbusd — out-of-sandbox Modbus helper.  TCP/UDP reuse
# ModbusService; RTU uses Tether's modbus stack (SerialPortLink +
# RtuChannel + BusExecutor).  Built only when the Tether modbus
# component is present; otherwise the in-process fallback stays.
if(TETHER_DIR AND EXISTS "${TETHER_BUILD_DIR}/lib/libtether_modbus_shared.so")
  add_executable(tplc-modbusd
    runtime/modbusd/modbusd_main.cpp
    runtime/host/src/ModbusService.cpp)
  target_include_directories(tplc-modbusd PRIVATE
    ${CMAKE_SOURCE_DIR}/runtime/modbusd
    ${CMAKE_SOURCE_DIR}/runtime/host/include
    ${CMAKE_SOURCE_DIR}/include
    ${TETHER_DIR}/include
    ${TETHER_DIR}/include/tether
    ${TETHER_BUILD_DIR}/include)
  target_compile_features(tplc-modbusd PRIVATE cxx_std_23)
  target_link_libraries(tplc-modbusd PRIVATE
    ${TETHER_BUILD_DIR}/lib/libtether_modbus_shared.so
    ${TETHER_BUILD_DIR}/lib/libtether_automation_shared.so
    pthread)
  set_target_properties(tplc-modbusd PROPERTIES
    BUILD_RPATH "${TETHER_BUILD_DIR}/lib"
    INSTALL_RPATH "${TETHER_BUILD_DIR}/lib")
endif()

# tplc-sockd — out-of-sandbox generic AF_INET sockets (FB_Socket/ADS).
add_executable(tplc-sockd runtime/sockd/sockd_main.cpp
  runtime/host/src/NetService.cpp)
target_include_directories(tplc-sockd PRIVATE
  ${CMAKE_SOURCE_DIR}/runtime/sockd
  ${CMAKE_SOURCE_DIR}/runtime/host/include
  ${CMAKE_SOURCE_DIR}/include)
target_compile_features(tplc-sockd PRIVATE cxx_std_20)

# tplc-uaad — out-of-sandbox OPC UA helper (open62541).
if(TPLC_ENABLE_OPCUA AND TPLC_OPEN62541_INCLUDE_DIR AND TPLC_OPEN62541_LIBRARY)
  add_executable(tplc-uaad runtime/uaad/uaad_main.cpp
    runtime/host/src/OpcUaService.cpp)
  target_include_directories(tplc-uaad PRIVATE
    ${CMAKE_SOURCE_DIR}/runtime/uaad
    ${CMAKE_SOURCE_DIR}/runtime/host/include
    ${CMAKE_SOURCE_DIR}/include
    ${TPLC_OPEN62541_INCLUDE_DIR})
  target_compile_definitions(tplc-uaad PRIVATE TPLC_HAVE_OPCUA)
  target_compile_features(tplc-uaad PRIVATE cxx_std_20)
  target_link_libraries(tplc-uaad PRIVATE ${TPLC_OPEN62541_LIBRARY})
endif()

# tplc-mmsd — out-of-sandbox IEC 61850 MMS helper (libiec61850).
if(TARGET iec61850)
  add_executable(tplc-mmsd runtime/mmsd/mmsd_main.cpp
    runtime/host/src/Iec61850Service.cpp)
  target_include_directories(tplc-mmsd PRIVATE
    ${CMAKE_SOURCE_DIR}/runtime/mmsd
    ${CMAKE_SOURCE_DIR}/runtime/host/include
    ${CMAKE_SOURCE_DIR}/include
    ${TPLC_IEC61850_INCDIRS})
  target_compile_definitions(tplc-mmsd PRIVATE TPLC_HAVE_IEC61850)
  target_compile_features(tplc-mmsd PRIVATE cxx_std_20)
  target_link_libraries(tplc-mmsd PRIVATE iec61850)
endif()

add_executable(tether-plc runtime/tether-plc/main.cpp runtime/tether-plc/support.cpp
  runtime/tether-plc/protocol_engines.cpp
  runtime/tether-plc/image_map_pump.cpp
  runtime/netd/netd_spawn.cpp runtime/mqttd/mqttd_spawn.cpp
  runtime/modbusd/modbusd_spawn.cpp runtime/sockd/sockd_spawn.cpp
  runtime/uaad/uaad_spawn.cpp runtime/mmsd/mmsd_spawn.cpp)
target_link_libraries(tether-plc PRIVATE tplc_bridge tplc_host tplc_image tplc_pkg)
# netd's curl engine is also a compile-time component of the runtime:
# monolithic programs run it on an in-process socketpair, while legacy
# dynamic mode can still spawn tplc-netd as a separate helper.  The
# framed protocol remains identical in both modes.
if(TPLC_ENABLE_SMTP AND CURL_FOUND)
  target_sources(tether-plc PRIVATE runtime/netd/netd_main.cpp)
  target_include_directories(tether-plc PRIVATE
    ${CMAKE_SOURCE_DIR}/runtime/netd ${TETHER_DIR}/include)
  target_compile_definitions(tether-plc PRIVATE
    TPLC_NETD_NO_MAIN TPLC_HAVE_NETD_ENGINE=1)
endif()
# The mqtt/modbus/socket/OPC-UA engines embed the same way: the framed
# control protocol is identical to the external helper; only the
# process boundary is removed for monolithic boots.  Each service
# implementation object already lives in tplc_host (legacy in-process
# fallback + the helper executables link it too), so embedding costs
# exactly one small translation unit per engine.
if(TPLC_ENABLE_MQTT AND TPLC_PAHO_BUILT)
  target_sources(tether-plc PRIVATE runtime/mqttd/mqttd_main.cpp)
  target_include_directories(tether-plc PRIVATE
    ${CMAKE_SOURCE_DIR}/runtime/mqttd)
  target_compile_definitions(tether-plc PRIVATE
    TPLC_MQTTD_NO_MAIN TPLC_HAVE_MQTTD_ENGINE=1 TPLC_HAVE_MQTT)
  if(pahomqttc_SOURCE_DIR)
    target_include_directories(tether-plc PRIVATE ${pahomqttc_SOURCE_DIR}/src)
  endif()
  if(TPLC_PAHO_INCLUDE_DIR)
    target_include_directories(tether-plc PRIVATE ${TPLC_PAHO_INCLUDE_DIR})
  endif()
endif()
if(TETHER_DIR AND EXISTS "${TETHER_BUILD_DIR}/lib/libtether_modbus_shared.so")
  target_sources(tether-plc PRIVATE runtime/modbusd/modbusd_main.cpp)
  target_include_directories(tether-plc PRIVATE
    ${CMAKE_SOURCE_DIR}/runtime/modbusd)
  target_compile_definitions(tether-plc PRIVATE
    TPLC_MODBUSD_NO_MAIN TPLC_HAVE_MODBUSD_ENGINE=1)
  target_link_libraries(tether-plc PRIVATE
    ${TETHER_BUILD_DIR}/lib/libtether_modbus_shared.so)
endif()
target_sources(tether-plc PRIVATE runtime/sockd/sockd_main.cpp)
target_include_directories(tether-plc PRIVATE
  ${CMAKE_SOURCE_DIR}/runtime/sockd)
target_compile_definitions(tether-plc PRIVATE
  TPLC_SOCKD_NO_MAIN TPLC_HAVE_SOCKD_ENGINE=1)
if(TPLC_ENABLE_OPCUA AND TPLC_OPEN62541_INCLUDE_DIR AND TPLC_OPEN62541_LIBRARY)
  target_sources(tether-plc PRIVATE runtime/uaad/uaad_main.cpp)
  target_include_directories(tether-plc PRIVATE
    ${CMAKE_SOURCE_DIR}/runtime/uaad ${TPLC_OPEN62541_INCLUDE_DIR})
  target_compile_definitions(tether-plc PRIVATE
    TPLC_UAAD_NO_MAIN TPLC_HAVE_UAAD_ENGINE=1 TPLC_HAVE_OPCUA)
endif()
# In-process EtherCAT master (scan-aligned pump thread).  The whole
# Tether-facing surface is confined to runtime/ecmaster — main.cpp only
# sees byte spans, so iterating on scan/compiler code never pays the
# template-heavy Tether compile cost.  Requires the same prerequisites
# as tplc-ec-pump; configure with -DTETHER_DIR=<path> if auto-detect
# misses the submodule.
if(_ec_pump_ok)
  target_sources(tether-plc PRIVATE
    runtime/ecmaster/ecmaster.cpp runtime/ecmaster/ecpump_thread.cpp)
  target_include_directories(tether-plc PRIVATE
    ${TETHER_DIR}/include
    ${TETHER_DIR}/include/tether
    ${TETHER_DIR}/build/include
    ${TETHER_DIR}/examples
    ${TETHER_DIR}/dependencies/magic_enum/include
    ${TETHER_DIR}/dependencies/blake3/c
    ${TETHER_DIR}/dependencies/libSLIPspeed/include
    ${TETHER_DIR}/dependencies/atomic_queue/include
    runtime/ecmaster)
  foreach(lib device_drivers ethercat_master ethercat_common hal common)
    target_link_libraries(tether-plc PRIVATE
      ${TETHER_BUILD_DIR}/lib/libtether_${lib}_shared.so)
  endforeach()
  target_compile_definitions(tether-plc PRIVATE TPLC_ENABLE_ECMASTER=1)
  # ld.bfd must chase transitive deps of the Tether shared libs
  # (ethercat_master NEEDs common etc.) — without an explicit rpath-link
  # the final link fails on their internal cross-references
  target_link_options(tether-plc PRIVATE
    "-Wl,-rpath-link,${TETHER_BUILD_DIR}/lib"
    "-Wl,--copy-dt-needed-entries")
  # Tether headers demand C++23 (bit_cast etc.) — same standard the
  # standalone pump target already uses
  set_target_properties(tether-plc PROPERTIES
    BUILD_RPATH "${TETHER_BUILD_DIR}/lib"
    CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON)
  message(STATUS "tether-plc: in-process EtherCAT master enabled")
endif()
set_target_properties(tether-plc PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})

# ------------------------------------------------------------------ #
# Tools
# ------------------------------------------------------------------ #
# The bridge logs through Tether's logging framework (uniform with
# the pump/runtime output) — Logger.cpp compiles nearly dependency-
# free straight into the library, same pattern as tplc_tether_io.
# TETHER_DIR is set above; probe it here so a missing submodule fails
# with instructions instead of a cryptic missing-header error.
if(NOT EXISTS "${TETHER_DIR}/include/logging/Logger.hpp")
  message(FATAL_ERROR
    "tether-plc-bridge needs the Tether submodule for its logging "
    "framework — run: git submodule update --init --recursive")
endif()

add_library(tplc_bridge STATIC
  runtime/bridge/src/ImageServer.cpp
  runtime/bridge/src/MapRunner.cpp
  runtime/bridge/src/Supervisor.cpp
  runtime/bridge/src/CatalogExporter.cpp
  ${TETHER_DIR}/src/logging/Logger.cpp)
target_include_directories(tplc_bridge PUBLIC runtime/bridge/include
  ${TETHER_DIR}/include ${TETHER_DIR}/include/tether)
target_include_directories(tplc_bridge PRIVATE ${TETHER_DIR}/src)
target_link_libraries(tplc_bridge PUBLIC tplc_image tplc_host)
set_target_properties(tplc_bridge PROPERTIES
  CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON)

add_executable(tether-plc-bridge runtime/tether-plc-bridge/main.cpp)
target_link_libraries(tether-plc-bridge PRIVATE tplc_bridge tplc_image tplc_pkg)
set_target_properties(tether-plc-bridge PROPERTIES
  CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON
  RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})

add_executable(tether-plc-sim runtime/tether-plc-sim/main.cpp)
target_link_libraries(tether-plc-sim PRIVATE tplc_image)
set_target_properties(tether-plc-sim PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})

add_executable(tplc-image tools/tplc_image_tool.c)
target_link_libraries(tplc-image PRIVATE tplc_image)

# The C++ tplc-ctl client and tplc-ctl-proxy were retired: `tplc ctl`
# (Rust, compiler/tplc) and `tplc serve`'s /ws endpoint replace them.
# Shell tests keep invoking $BUILD/tplc-ctl — this shim forwards to
# `tplc ctl`, which accepts the same <sock> <op> [args] order.
set(TPLC_BIN "" CACHE FILEPATH "path to the Rust tplc binary")
if(NOT TPLC_BIN)
  set(TPLC_BIN "${CMAKE_SOURCE_DIR}/compiler/target/debug/tplc")
endif()
# Always emit the shim: it probes debug/release tplc at *runtime*, so it
# works regardless of whether the Rust tools were built before or after
# this configure ran (CI builds C++ first, cargo second).
file(WRITE "${CMAKE_BINARY_DIR}/tplc-ctl"
"#!/bin/sh
# tplc-ctl compat shim — forwards to `tplc ctl` (Rust CLI).
for p in \"${TPLC_BIN}\" \\
         \"${CMAKE_SOURCE_DIR}/compiler/target/debug/tplc\" \\
         \"${CMAKE_SOURCE_DIR}/compiler/target/release/tplc\"; do
  [ -x \"\$p\" ] && exec \"\$p\" ctl \"\$@\"
done
echo \"tplc-ctl: tplc binary not found — run 'cargo build -p tplc' first\" >&2
exit 127
")
file(CHMOD "${CMAKE_BINARY_DIR}/tplc-ctl"
     PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE
                 GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)

# ------------------------------------------------------------------ #
# tplc-io: tether_io server exposing the ctl.sock surface.
# Compiles a sliced tether_io_protocol from the Tether submodule
# (server + TCP + schema + streaming; no client/ws/serial). Skipped
# silently when the submodule is not initialized.
# ------------------------------------------------------------------ #
if(EXISTS "${TETHER_DIR}/include/tether/io/Server.hpp" AND
   EXISTS "${TETHER_DIR}/dependencies/libSLIPspeed/include" AND
   EXISTS "${TETHER_DIR}/dependencies/blake3/c/blake3.c")
  set(_io ${TETHER_DIR}/src/io)
  set(_slip ${TETHER_DIR}/dependencies/libSLIPspeed)
  set(_b3 ${TETHER_DIR}/dependencies/blake3/c)
  add_library(tplc_tether_io STATIC
    ${_io}/Protocol.cpp
    ${_io}/Registry.cpp
    ${_io}/SlipTransport.cpp
    ${_io}/SchemaDigest.cpp
    ${_io}/ThresholdFilter.cpp
    ${_io}/Datalogging.cpp
    ${_io}/Session.cpp
    ${_io}/Session_handlers.cpp
    ${_io}/Session_peer.cpp
    ${_io}/Session_streaming.cpp
    ${_io}/Server.cpp
    ${_io}/TcpTransport.cpp
    ${_io}/TetherIOClient.cpp
    ${TETHER_DIR}/src/logging/Logger.cpp
    ${TETHER_DIR}/src/logging/DeduplicatingLogger.cpp
    ${_b3}/blake3.c ${_b3}/blake3_dispatch.c ${_b3}/blake3_portable.c
    ${_slip}/src/Buffer.cpp ${_slip}/src/Decoder.cpp ${_slip}/src/Encoder.cpp)
  target_include_directories(tplc_tether_io PUBLIC
    ${TETHER_DIR}/include ${TETHER_DIR}/include/tether
    ${_b3} ${_slip}/include)
  target_include_directories(tplc_tether_io PRIVATE ${TETHER_DIR}/src)
  target_compile_definitions(tplc_tether_io PUBLIC
    TETHER_IO_TRANSPORT_WS=0 TETHER_IO_TRANSPORT_SERIAL=0)
  target_compile_definitions(tplc_tether_io PRIVATE
    BLAKE3_NO_SSE2 BLAKE3_NO_SSE41 BLAKE3_NO_AVX2 BLAKE3_NO_AVX512
    BLAKE3_USE_NEON=0)
  set_target_properties(tplc_tether_io PROPERTIES
    CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON)

  add_executable(tplc-io
    runtime/tplc-io/main.cpp
    runtime/tplc-io/plumbing.cpp
    runtime/tplc-io/ctl_json.cpp
    runtime/tplc-io/schema.cpp
    runtime/tplc-io/status.cpp
    runtime/tplc-io/typc.cpp
    runtime/tplc-io/registry.cpp)
  target_link_libraries(tplc-io PRIVATE tplc_tether_io)
  target_include_directories(tplc-io PRIVATE runtime/tplc-io)
  set_target_properties(tplc-io PROPERTIES
    CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})

  # probe client: drives a live tplc-io for the ctest acceptance
  add_executable(tplc-io-probe runtime/tplc-io/probe.cpp)
  target_link_libraries(tplc-io-probe PRIVATE tplc_tether_io)
  set_target_properties(tplc-io-probe PROPERTIES
    CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})

  # generic tether_io client: list/get/set catalog entries on any
  # tether_io TCP server (slave chain, ec-pump, tplc-io)
  add_executable(tplc-io-cli runtime/tplc-io/cli.cpp)
  target_link_libraries(tplc-io-cli PRIVATE tplc_tether_io)
  target_include_directories(tplc-io-cli PRIVATE runtime/tplc-io)
  set_target_properties(tplc-io-cli PROPERTIES
    CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
  message(STATUS "tplc-io: tether_io provider enabled (TETHER_DIR=${TETHER_DIR})")
else()
  message(STATUS "tplc-io: skipped (init the Tether/ submodule)")
endif()

# tplc_host: enable the IO-backed tplc-motion backend (MotionIoService)
# when the sliced Tether IO static lib is available. Point it at a
# Tether IO endpoint with TPLC_MOTION_IO; without it the in-process
# MotionService remains the backend.
if(TARGET tplc_tether_io)
  set_source_files_properties(runtime/host/src/MotionIoService.cpp
                              runtime/host/src/NciIoService.cpp
                              runtime/host/src/FifoIoService.cpp
                              runtime/host/src/KinIoService.cpp
                              runtime/host/src/KinService.cpp
                              runtime/host/src/McGroupService.cpp
                              runtime/host/src/CamService.cpp
                              runtime/host/src/PathService.cpp
                              runtime/host/src/EcSyncService.cpp
                              runtime/host/src/EcDiagService.cpp
                              runtime/host/src/CanopenService.cpp
                              runtime/host/src/IoLinkService.cpp
                              runtime/host/src/ProfinetService.cpp
                              runtime/host/src/SoeService.cpp
                              runtime/host/src/VoeService.cpp
                              runtime/host/src/EoeService.cpp
                              runtime/host/src/AoeService.cpp
    PROPERTIES COMPILE_OPTIONS "-std=c++23")
  target_compile_definitions(tplc_host PRIVATE TPLC_HAVE_TETHER_IO)
  target_include_directories(tplc_host PRIVATE
    ${TETHER_DIR}/dependencies/eigen)
  target_link_libraries(tplc_host PUBLIC tplc_tether_io)
  message(STATUS "tplc_host: Tether IO motion backend enabled")
endif()

# ------------------------------------------------------------------ #
# tplc-ec-pump: EtherCAT master pump bridging the emulated Beckhoff
# fleet's PDO entries to the bridge simdir transport.  Includes the
# fleet/master helpers from the Tether submodule's examples/ and links
# its shared component libraries, so it needs a configured Tether
# build tree inside the submodule (Tether/build: include + lib).
# ------------------------------------------------------------------ #
if(_ec_pump_ok AND TARGET tplc_tether_io)
  add_executable(tplc-ec-pump runtime/ecpump/main.cpp)
  target_include_directories(tplc-ec-pump PRIVATE
    ${TETHER_DIR}/include
    ${TETHER_DIR}/include/tether
    ${TETHER_DIR}/build/include
    ${TETHER_DIR}/examples
    ${TETHER_DIR}/dependencies/magic_enum/include
    ${TETHER_DIR}/dependencies/blake3/c
    ${TETHER_DIR}/dependencies/libSLIPspeed/include
    ${TETHER_DIR}/dependencies/atomic_queue/include
    runtime/tplc-io)
  target_link_libraries(tplc-ec-pump PRIVATE tplc_tether_io)
  foreach(lib device_drivers ethercat_master ethercat_common hal common)
    target_link_libraries(tplc-ec-pump PRIVATE
      ${TETHER_BUILD_DIR}/lib/libtether_${lib}_shared.so)
  endforeach()
  set_target_properties(tplc-ec-pump PROPERTIES
    CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
    BUILD_RPATH "${TETHER_BUILD_DIR}/lib")
  message(STATUS "tplc-ec-pump: EtherCAT fleet pump enabled (TETHER_DIR=${TETHER_DIR})")
elseif(TETHER_DIR)
  message(STATUS "tplc-ec-pump: skipped (init Tether/ submodule and build Tether/build)")
endif()

# ------------------------------------------------------------------ #
# Tests: stub modules (hand-written .so fixtures)
# ------------------------------------------------------------------ #
set(STUB_VERSION_SCRIPT ${CMAKE_SOURCE_DIR}/tests/abi/exports.map)

function(add_stub name)
  add_library(${name} MODULE tests/abi/stub_module.c)
  set_target_properties(${name} PROPERTIES
    PREFIX "" OUTPUT_NAME "${name}" SUFFIX ".so")
  target_include_directories(${name} PRIVATE tests/abi)
  target_compile_options(${name} PRIVATE
    -fno-exceptions -fno-unwind-tables -fno-asynchronous-unwind-tables)
  target_link_options(${name} PRIVATE
    -Wl,--version-script=${STUB_VERSION_SCRIPT} -Wl,-z,defs)
  # stub .so fixtures model shipped modules: the post-link scanner
  # (ElfScan) rejects sanitizer-instrumented DT_NEEDED/imports, so
  # fixtures build un-instrumented even under sanitizer suite builds
  if(CMAKE_C_FLAGS MATCHES "sanitize")
    target_compile_options(${name} PRIVATE -fno-sanitize=all)
    target_link_options(${name} PRIVATE -fno-sanitize=all)
  endif()
endfunction()

add_stub(stub_v1)
target_compile_definitions(stub_v1 PRIVATE TPLC_STUB_V=1)
add_stub(stub_v2)
target_compile_definitions(stub_v2 PRIVATE TPLC_STUB_V=2)
add_stub(stub_bad_abi)
target_compile_definitions(stub_bad_abi PRIVATE TPLC_STUB_V=1 TPLC_STUB_BAD_ABI=1)

# ------------------------------------------------------------------ #
# Tests
# ------------------------------------------------------------------ #
add_executable(image_conformance tests/image/image_conformance.c)
target_include_directories(image_conformance PRIVATE tests)
target_link_libraries(image_conformance PRIVATE tplc_image)
add_test(NAME image_conformance COMMAND image_conformance)

add_executable(abi_conformance tests/abi/abi_conformance.cpp)
target_include_directories(abi_conformance PRIVATE tests tests/abi)
target_link_libraries(abi_conformance PRIVATE tplc_host tplc_image)
target_compile_definitions(abi_conformance PRIVATE
  STUB_V1_PATH="$<TARGET_FILE:stub_v1>"
  STUB_V2_PATH="$<TARGET_FILE:stub_v2>"
  STUB_BAD_ABI_PATH="$<TARGET_FILE:stub_bad_abi>")
add_dependencies(abi_conformance stub_v1 stub_v2 stub_bad_abi)
add_test(NAME abi_conformance COMMAND abi_conformance)

# MCU static-link shim (plan/18-mcu-path.md §7 crit 3): both module
# images linked into one host binary — no dlopen, no ELF parsing, no
# files, no mmap, no threads. ABI symbols are macro-renamed per
# version so two modules coexist and resolve through a static table.
set(SHIM_ABI_SYMS abi_version get_descriptor init shutdown
    task_run migrate)
function(add_shim_module name ver)
  set(defs -DTPLC_STUB_V=${ver})
  foreach(s ${SHIM_ABI_SYMS})
    list(APPEND defs "-Dtplc_${s}=tplc_${name}_${s}")
  endforeach()
  add_custom_command(
    OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/${name}_shim.o
    COMMAND ${CMAKE_C_COMPILER} ${defs}
            -I${CMAKE_SOURCE_DIR}/include -I${CMAKE_SOURCE_DIR}/tests/abi
            -O2 -fno-exceptions -c ${CMAKE_SOURCE_DIR}/tests/abi/stub_module.c
            -o ${CMAKE_CURRENT_BINARY_DIR}/${name}_shim.o
    DEPENDS ${CMAKE_SOURCE_DIR}/tests/abi/stub_module.c)
endfunction()
add_shim_module(v1 1)
add_shim_module(v2 2)
add_executable(mcu_shim_host tests/abi/mcu_shim_host.c
  ${CMAKE_CURRENT_BINARY_DIR}/v1_shim.o
  ${CMAKE_CURRENT_BINARY_DIR}/v2_shim.o)
target_include_directories(mcu_shim_host PRIVATE include tests/abi)
add_test(NAME mcu_shim
  COMMAND bash ${CMAKE_SOURCE_DIR}/tests/abi/mcu_shim.sh
          $<TARGET_FILE:mcu_shim_host>)

add_executable(ctl_smoke tests/runtime/ctl_smoke.cpp)
target_include_directories(ctl_smoke PRIVATE tests tools)
target_link_libraries(ctl_smoke PRIVATE tplc_host tplc_image)
target_compile_definitions(ctl_smoke PRIVATE
  TETHER_PLC_PATH="$<TARGET_FILE:tether-plc>"
  STUB_V1_PATH="$<TARGET_FILE:stub_v1>")
add_dependencies(ctl_smoke tether-plc stub_v1)
add_test(NAME ctl_smoke COMMAND ctl_smoke)

# post-link scanner fixtures (doc 15 §4.3): evil .so must be rejected,
# forbidden bytes inside immediates must NOT false-positive
function(add_scan_fixture name src)
  add_library(${name} MODULE tests/scan/${src})
  set_target_properties(${name} PROPERTIES
    PREFIX "" OUTPUT_NAME "${name}" SUFFIX ".so")
  target_compile_options(${name} PRIVATE
    -fno-exceptions -fno-unwind-tables -fno-asynchronous-unwind-tables)
  if(CMAKE_C_FLAGS MATCHES "sanitize")
    target_compile_options(${name} PRIVATE -fno-sanitize=all)
    target_link_options(${name} PRIVATE -fno-sanitize=all)
  endif()
endfunction()

add_scan_fixture(scan_evil_syscall evil_syscall.c)
add_scan_fixture(scan_evil_int80   evil_int80.c)
add_scan_fixture(scan_evil_import  evil_import.c)
add_scan_fixture(scan_good_imm     good_immediates.c)

# perf-evidence fixture: uncooperative spin module for watchdog
# latency measurement (tests/perf/evidence.sh)
add_library(hang_spin MODULE tests/perf/hang_spin.c)
set_target_properties(hang_spin PROPERTIES
  PREFIX "" OUTPUT_NAME "hang_spin" SUFFIX ".so")
target_include_directories(hang_spin PRIVATE include)
target_compile_options(hang_spin PRIVATE
  -fno-exceptions -fno-unwind-tables -fno-asynchronous-unwind-tables)

# sandbox-enforcement: a valid ABI module importing socket() — the
# import scanner must reject it (layer 1); and a probe binary that
# applies the sandbox then tests socket() families (layer 2)
add_library(scan_evil_inet MODULE tests/scan/evil_inet.c)
set_target_properties(scan_evil_inet PROPERTIES
  PREFIX "" OUTPUT_NAME "scan_evil_inet" SUFFIX ".so")
target_include_directories(scan_evil_inet PRIVATE include)
target_compile_options(scan_evil_inet PRIVATE
  -fno-exceptions -fno-unwind-tables -fno-asynchronous-unwind-tables)
if(CMAKE_C_FLAGS MATCHES "sanitize")
  target_compile_options(scan_evil_inet PRIVATE -fno-sanitize=all)
  target_link_options(scan_evil_inet PRIVATE -fno-sanitize=all)
endif()

add_executable(sandbox_probe tests/scan/sandbox_probe.cpp)
target_link_libraries(sandbox_probe PRIVATE tplc_host)

add_executable(module_scan tests/scan/module_scan.cpp)
target_link_libraries(module_scan PRIVATE tplc_host)
add_dependencies(module_scan scan_evil_syscall scan_evil_int80
  scan_evil_import scan_evil_inet scan_good_imm stub_v1 stub_v2)
add_test(NAME sig_policy
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/scan/sig_policy.sh)
set_tests_properties(sig_policy PROPERTIES SKIP_RETURN_CODE 77)

# plan 20: update-auth strict + trust rotation/revocation
add_test(NAME update_auth
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/scan/update_auth.sh)
set_tests_properties(update_auth PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 90 RESOURCE_LOCK plc_scan)
add_test(NAME module_scan COMMAND module_scan
  $<TARGET_FILE:scan_evil_syscall> reject
  $<TARGET_FILE:scan_evil_int80>   reject
  $<TARGET_FILE:scan_evil_import>  reject
  $<TARGET_FILE:scan_evil_inet>    reject
  $<TARGET_FILE:scan_good_imm>     ok
  $<TARGET_FILE:stub_v1>           ok
  $<TARGET_FILE:stub_v2>           ok)

# doc 15 §3 acceptance: sandbox active, UDS-only socket gate enforced
add_test(NAME sandbox_enforce COMMAND bash
  ${CMAKE_SOURCE_DIR}/tests/scan/sandbox_enforce.sh
  $<TARGET_FILE:tether-plc> $<TARGET_FILE:tplc-image>
  ${CMAKE_BINARY_DIR}/tplc-ctl
  $<TARGET_FILE:sandbox_probe> $<TARGET_FILE:stub_v1>)
add_dependencies(sandbox_probe tether-plc tplc-image)
set_tests_properties(sandbox_enforce PROPERTIES SKIP_RETURN_CODE 77)

# doc 15 §5 acceptance: role-gated ops, durable journal, rate limit
add_test(NAME authz_audit COMMAND bash
  ${CMAKE_SOURCE_DIR}/tests/scan/authz_audit.sh
  $<TARGET_FILE:tether-plc> $<TARGET_FILE:tplc-image>
  ${CMAKE_BINARY_DIR}/tplc-ctl $<TARGET_FILE:stub_v1>)
set_tests_properties(authz_audit PROPERTIES SKIP_RETURN_CODE 77)

# doc 15 §2 acceptance: safety channels deny force/write, reads stay open
add_test(NAME safety_boundary COMMAND bash
  ${CMAKE_SOURCE_DIR}/tests/scan/safety_boundary.sh)
set_tests_properties(safety_boundary PROPERTIES SKIP_RETURN_CODE 77)

# doc 16 §9: v2 status object, strict transitions, events, epoch
add_test(NAME mgmt_surface COMMAND bash
  ${CMAKE_SOURCE_DIR}/tests/scan/mgmt_surface.sh)
set_tests_properties(mgmt_surface PROPERTIES SKIP_RETURN_CODE 77 RESOURCE_LOCK plc_scan)

# watchdog escalation: uncooperative task must fault the image flag
# and _exit at ~2x hang-timeout (needs hang_spin fixture)
add_dependencies(tether-plc hang_spin)
add_test(NAME watchdog_escalation COMMAND bash
  ${CMAKE_SOURCE_DIR}/tests/fault/watchdog_escalation.sh)
set_tests_properties(watchdog_escalation PROPERTIES SKIP_RETURN_CODE 77 RESOURCE_LOCK plc_scan)

# live attach over tether_io: tplc-io TCP bridge + probe client
if(TARGET tplc-io-probe)
  add_test(NAME tplc_io_attach COMMAND bash
    ${CMAKE_SOURCE_DIR}/tests/scan/tplc_io_attach.sh)
  set_tests_properties(tplc_io_attach PROPERTIES SKIP_RETURN_CODE 77 RESOURCE_LOCK plc_scan)
endif()

# doc 15 §6: license manifest gate (skips when cargo metadata unusable)
add_test(NAME license_manifest COMMAND python3
  ${CMAKE_SOURCE_DIR}/tools/license_manifest.py --check
  --manifest /dev/null)
set_tests_properties(license_manifest PROPERTIES SKIP_RETURN_CODE 77)

add_executable(pkg_conformance tests/pkg/pkg_conformance.cpp)
target_link_libraries(pkg_conformance PRIVATE tplc_pkg)
target_compile_definitions(pkg_conformance PRIVATE
  PKG_FIXTURE_PATH="${CMAKE_SOURCE_DIR}/tests/pkg/fixtures/sample.tplc")
add_test(NAME pkg_conformance
  COMMAND pkg_conformance "${CMAKE_SOURCE_DIR}/tests/pkg/fixtures/sample.tplc")

add_executable(retain_store tests/runtime/retain_store.cpp)
target_include_directories(retain_store PRIVATE tests)
target_link_libraries(retain_store PRIVATE tplc_host)
add_test(NAME retain_store COMMAND retain_store)

add_executable(fault_injection tests/fault/fault_injection.cpp)
target_include_directories(fault_injection PRIVATE tests)
target_link_libraries(fault_injection PRIVATE tplc_host tplc_image)
target_compile_definitions(fault_injection PRIVATE
  TETHER_PLC_PATH="$<TARGET_FILE:tether-plc>"
  STUB_V1_PATH="$<TARGET_FILE:stub_v1>")
add_dependencies(fault_injection tether-plc stub_v1)
add_test(NAME fault_injection COMMAND fault_injection)

# online-change e2e: drives the real runtime + compiled packages;
# skips (rc 77) when tplcc/python3 are unavailable. Native-only: tplcc
# emits host-arch .so files that a cross-built tether-plc cannot load.
if(NOT CMAKE_CROSSCOMPILING)
  # post-255 STRING ABI regression: u16 length prefix, literal/concat/
  # slice/compare behavior past the legacy one-byte ceiling
  add_test(NAME string_wide_io
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      bash ${CMAKE_SOURCE_DIR}/tests/strings/string_wide_io.sh)
  set_tests_properties(string_wide_io PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 60 RESOURCE_LOCK plc_scan)

  add_test(NAME online_change_e2e
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      bash ${CMAKE_SOURCE_DIR}/tests/online_change/e2e.sh)
  set_tests_properties(online_change_e2e PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # FBD gallery: ST/FBD pairs must produce identical %Q images
  add_test(NAME fbd_gallery_e2e
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/fbd_gallery/e2e.sh)
  set_tests_properties(fbd_gallery_e2e PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # ladder diagrams: ST/LD pairs must produce identical %Q images —
  # positional rung lowering (y-band rung, x-order series chain)
  add_test(NAME ld_diagrams
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/ld/e2e.sh)
  set_tests_properties(ld_diagrams PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # mixed FBD+ST compilation: one module, bidirectional POU calls,
  # inline st blocks, multi-program packages, merge diagnostics
  add_test(NAME mixed_fbd_st
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/mixed/e2e.sh)
  set_tests_properties(mixed_fbd_st PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # tplc serve /ws: compile/catalog meta-ops + degraded ctl path
  add_test(NAME serve_ws
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/serve/e2e.sh)
  set_tests_properties(serve_ws PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 300)

  # SSH remote deployment: localhost-only, opt-in by existing passwordless
  # OpenSSH access; install/no-op/freeze-replacement/systemd supervision.
  add_test(NAME serve_remote_ssh_e2e
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/serve/remote_ssh_e2e.sh)
  set_tests_properties(serve_remote_ssh_e2e PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 300)

  # tplc serve --auto-rt: SIGTERM must reap the deploy-map bridge, its
  # plc child/helpers, and the process-image shm — not just the pumps.
  add_test(NAME serve_auto_rt_shutdown
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/serve/auto_rt_shutdown.sh)
  set_tests_properties(serve_auto_rt_shutdown PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120)

  # bus_scan stale-pump recovery: resolved binary predating --scan must
  # be retried (same path included — the file may be rebuilt mid-scan)
  # and reported as a stale build, not a bare arg-parse error
  add_test(NAME serve_stale_pump
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/serve/stale_pump_e2e.sh)
  set_tests_properties(serve_stale_pump PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 60)

  # device blocks: EK-style terminals alias located vars, DI→logic→DO
  add_test(NAME device_blocks
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/device/e2e.sh)
  set_tests_properties(device_blocks PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # shadow-run e2e (doc 19): candidate compare, isolation, promote
  add_test(NAME shadow_e2e
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      bash ${CMAKE_SOURCE_DIR}/tests/shadow/e2e.sh)
  set_tests_properties(shadow_e2e PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # debug-plane stress: boundary-consistent reads never tear a
  # multi-byte field mid-update (doc 12 §10.3)
  add_test(NAME debug_stress
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      bash ${CMAKE_SOURCE_DIR}/tests/debug/stress.sh)
  set_tests_properties(debug_stress PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # flight recorder: an induced task fault freezes the ring and the
  # pre-fault channel scans survive for TRACE_READ (doc 12 §10.5)
  # tplcc --target emits a monolithic object for a foreign triple
  add_test(NAME mcu_target
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/abi/mcu_target.sh)
  set_tests_properties(mcu_target PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 60)

  # ARM target_obj links into a bare-metal ELF (arm-none-eabi-gcc)
  add_test(NAME mcu_link
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/abi/mcu_link.sh)
  set_tests_properties(mcu_link PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 60)

  # ARM module executes init/task/io under qemu-arm user mode
  # (QEMU_ARM env or qemu-arm on PATH; skips without it)
  add_test(NAME mcu_exec
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/abi/mcu_exec.sh)
  set_tests_properties(mcu_exec PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120)

  # static-link shim cross-compiled for ARM and run under qemu-arm
  add_test(NAME mcu_shim_arm
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/abi/mcu_shim_arm.sh)
  set_tests_properties(mcu_shim_arm PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120)

  # TPLB PIC blob: tplcc --pic-blob → loader places + fixes up the
  # image with no target linker; module runs under qemu-arm
  add_test(NAME mcu_blob
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/abi/mcu_blob.sh)
  set_tests_properties(mcu_blob PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120)

  # library packages: tplcc build --library (kind=library manifest,
  # POU object, ST sources) + --lib source-inclusion consumption
  add_test(NAME library_pkg
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/pkg/library.sh)
  set_tests_properties(library_pkg PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120)

  # project builds carry the project name: build/<project>.tplc, not a
  # shared app.tplc that makes every project's artifact look identical
  add_test(NAME project_package_name
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      bash ${CMAKE_SOURCE_DIR}/tests/pkg/project_package_name.sh)
  set_tests_properties(project_package_name PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120)

  # Atc_TempCtrl advanced temperature-control library (plan 21 C0
  # consumer): PID/cascade/Smith, LQR/LQG + autotuners, profile
  # programmer — packaged as --library, consumed via --lib, and
  # self-checked on the MIR interpreter (vectors emit bits on %Q)
  add_test(NAME tempctrl_lib
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/tempctrl/e2e.sh)
  set_tests_properties(tempctrl_lib PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 300)

  # TwinCAT T0 compat libraries (plan 21 C1): compat/tc2/*.st as
  # --library packages consumed via --lib, replayed on the real runtime
  add_test(NAME tc2_compat
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2.sh)
  set_tests_properties(tc2_compat PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # Tc2_TcpIp compat (plan 21 C2): tplc-net loopback e2e through the
  # real runtime (sockets, not mocks)
  add_test(NAME tc2_tcpip
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_tcpip.sh)
  set_tests_properties(tc2_tcpip PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # Tc2_SerialCom compat (plan 21 C2): tplc-serial pty loopback e2e
  # through the real runtime (termios, not mocks)
  add_test(NAME tc2_serial
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_serial.sh)
  set_tests_properties(tc2_serial PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # Tc2_System ADS compat (plan 21 C2): tplc-ads AMS/TCP exchange e2e
  # through the real runtime against a python ADS peer (wire protocol)
  add_test(NAME tc2_system_ads
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_system_ads.sh)
  set_tests_properties(tc2_system_ads PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # Tc3_RealtimeMonitoring compat (plan 21 C3): tplc-rtmon mark ring
  # e2e through the real runtime (timestamped marks, count, indexed
  # reads, range error, clear)
  add_test(NAME tc3_rtmon
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/compat/tc3_rtmon.sh)
  set_tests_properties(tc3_rtmon PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # Tc2_ModbusSrv compat (plan 21 C4): tplc-modbus TCP exchange e2e
  # through the real runtime against a python Modbus peer (wire protocol)
  add_test(NAME tc2_modbussrv
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_modbussrv.sh)
  set_tests_properties(tc2_modbussrv PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # Tc2_ModbusRTU compat (plan 21 C4): tplc-modbus RTU transport e2e
  # through the real runtime against a pty Modbus RTU slave peer
  add_test(NAME tc2_modbusrtu
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_modbusrtu.sh)
  set_tests_properties(tc2_modbusrtu PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # Tc3_sACN compat (plan 21 C4): tplc-sacn E1.31 multicast source +
  # receiver e2e against a python sACN peer (priority preemption and
  # drop accounting)
  add_test(NAME tc3_sacn
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/compat/tc3_sacn.sh)
  set_tests_properties(tc3_sacn PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # Tc3_BACnet compat (plan 21 C4): tplc-bacnet BACnet/IP client e2e
  # (Who-Is/I-Am, ReadProperty, WriteProperty, Error) against a
  # python BACnet peer on UDP 47808
  add_test(NAME tc3_bacnet
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/compat/tc3_bacnet.sh)
  set_tests_properties(tc3_bacnet PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # Tc3_BACnet ABI v2 listener e2e: persistent UDP listener,
  # SubscribeCOV + Simple-ACK, COV-Notification decode,
  # Who-Has/I-Have, subscription cancel — unicast only
  add_test(NAME tc3_bacnet_cov
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/compat/tc3_bacnet_cov.sh)
  set_tests_properties(tc3_bacnet_cov PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # Tc3_PJLink compat (plan 21 C4): tplc-pjlink PJLink projector
  # client e2e (POWR/INPT/AVMT, MD5 auth, ERRA, ERR1) against a
  # python PJLink peer on TCP 4352
  add_test(NAME tc3_pjlink
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/compat/tc3_pjlink.sh)
  set_tests_properties(tc3_pjlink PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # Tc3_S7Comm + Tc2_S5S7Com compat (plan 21 C4): tplc-s7
  # S7comm client e2e (connect/read/write/bit/s7err/connerr/
  # close) against a python S7 peer on TCP 1102
  add_test(NAME tc3_s7comm
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/compat/tc3_s7comm.sh)
  set_tests_properties(tc3_s7comm PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # Tc2_S5S7Com S5 compat: tplc-s5 RK512/3964 client e2e
  # (open/fetch/write/readback/s5err/connerr/close) against a
  # python S5 peer on TCP 1103
  add_test(NAME tc2_s5s7com
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_s5s7com.sh)
  set_tests_properties(tc2_s5s7com PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # Tc3_FTP + Tc2_FTP compat (plan 21 C4): tplc-ftp PASV client
  # e2e (connect/size/mkd/retr/list/stor/exists/rename/connerr/
  # close) against a python FTP peer on TCP 2121
  add_test(NAME tc3_ftp
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/compat/tc3_ftp.sh)
  set_tests_properties(tc3_ftp PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # Tc2_SMS + Tc2_SMTP compat (plan 21 C4): tplc-smtp RFC 5321
  # client + GSM AT SMS over tplc-serial e2e against python peers
  # (pty AT modem + TCP 2525 SMTP with AUTH LOGIN)
  add_test(NAME tc2_sms_sms
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_sms_sms.sh)
  set_tests_properties(tc2_sms_sms PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # SMTP TLS modes (ABI v2): STARTTLS/implicit-TLS through libcurl
  # against a self-signed python peer — skip-verify delivers, full
  # verification rejects, verify-fail message never leaks
  add_test(NAME smtp_tls
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/compat/smtp_tls.sh)
  set_tests_properties(smtp_tls PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # Tc2_IEC60870_5_10x compat (plan 21 C4): tplc-iec870
  # IEC 60870-5-104 client e2e (STARTDT/STOPDT/TESTFR, I/S/U
  # APCI, ASDU rx/tx, CP56Time2a, helpers) against a python
  # 104 slave peer on TCP 2480
  add_test(NAME tc3_iec870
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/compat/tc3_iec870.sh)
  set_tests_properties(tc3_iec870 PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # tplc-motion / FB_MotionAxis e2e (plan 21 C5): simulated
  # CiA402 axis create, PP-position move, velocity mode, error
  # paths and destroy through tether-plc-sim; in-process, no peer
  add_test(NAME tc2_motion
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_motion.sh)
  set_tests_properties(tc2_motion PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # Tc2_MC2 axis-management wrappers e2e (plan 21 C5): MC_Power /
  # MC_Reset / MC_SetPosition (abs+rel) / MC_Read* over the
  # simulated CiA402 axis; in-process, no peer
  add_test(NAME tc2_mc2
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_mc2.sh)
  set_tests_properties(tc2_mc2 PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # Tc2_MC2 motion-command wrappers e2e (plan 21 C5): MC_Power /
  # MC_MoveAbsolute / MC_MoveRelative / MC_MoveVelocity / MC_Stop /
  # MC_Halt / MC_Home / MC_Jog over the simulated CiA402 axis;
  # in-process, no peer
  add_test(NAME tc2_mc2_motion
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_mc2_motion.sh)
  set_tests_properties(tc2_mc2_motion PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # Tc2_MC2 tranche-4 wrappers e2e: MC_MoveModulo (shortest +
  # positive), MC_Write/ReadParameter, MC_Read/WriteBoolParameter,
  # MC_SetOverride, PLCopen operating-state machine, MC_Halt;
  # in-process, no peer
  add_test(NAME tc2_mc2_modulo
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_mc2_modulo.sh)
  set_tests_properties(tc2_mc2_modulo PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # Tc2_MC2 tranche-5 wrappers e2e: two simulated axes (master +
  # slave), MC_TouchProbe position latch, MC_GearIn velocity-ratio
  # coupling, MC_GearOut, MC_Halt; in-process, no peer
  add_test(NAME tc2_mc2_gear
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_mc2_gear.sh)
  set_tests_properties(tc2_mc2_gear PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # Tc2_MC2 MC_AbortTrigger/MC_TouchProbe e2e: one simulated axis,
  # power + position preset, probe arm, abort via the shared
  # per-axis probe-abort object 0x2001, re-arm + trigger capture,
  # power off; in-process, no peer
  add_test(NAME tc2_mc2_probe
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_mc2_probe.sh)
  set_tests_properties(tc2_mc2_probe PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # Tc2_MC2_XFC e2e: kinematic blocks over the TON scan clock,
  # position/time/break cams, digital cam switches and the XFC
  # touch probe on one simulated axis; in-process, no peer
  add_test(NAME tc2_mc2_xfc
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_mc2_xfc.sh)
  set_tests_properties(tc2_mc2_xfc PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # Tc2_NCI channel-interpolation e2e: 3-axis group powered, a
  # coordinated FB_NciLine move streaming CSP setpoints, return move,
  # and a group E-stop; in-process, no peer
  add_test(NAME tc2_nci
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_nci.sh)
  set_tests_properties(tc2_nci PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # Tc2_NcFifoAxes e2e: two simulated axes integrated into a FiFo
  # channel, LREAL row writes, start/drain on the scan clock,
  # overwrite rerun and disintegrate; in-process, no peer
  add_test(NAME tc2_ncfifoaxes
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_ncfifoaxes.sh)
  set_tests_properties(tc2_ncfifoaxes PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # Tc2_NcKinematicTransformation e2e: planar2d + serial6 UR5
  # objects, ACS/MCS axis binding, forward + IK transforms, param
  # lock, rotation save/restore, group reset, status, error paths;
  # in-process Tether kinematics engine, no peer
  add_test(NAME tc2_nckin
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_nckin.sh)
  set_tests_properties(tc2_nckin PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # Tc3_MC2_AdvancedHoming e2e: ref-pulse/absolute-switch/limit-
  # switch/block/block-lag searches, detection variants, finish/
  # abort/home-direct finalizers, flying reference and error paths
  # on one simulated axis; in-process, no peer
  add_test(NAME tc3_mc2_ah
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/compat/tc3_mc2_ah.sh)
  set_tests_properties(tc3_mc2_ah PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 300 RESOURCE_LOCK plc_scan)

  # Tc3_McCoordinatedMotion group-admin e2e: add/remove/ungroup,
  # enable/disable/reset, status/error readback, override,
  # setpoint source, coordinate transform, membership readback and
  # the empty-group enable error on the in-process tplc-mcgroup
  # service; motion execution is deferred to the trajectory engine
  add_test(NAME tc3_mcgroup
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/compat/tc3_mcgroup.sh)
  set_tests_properties(tc3_mcgroup PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # Tc3_Mc3Ptp e2e: torque/hardware-parameter access,
  # wait-for-stable, accepted no-op FBs (SetHomingState,
  # LoadControl, ActivateExternalSetpointGeneration) and fault
  # injection via the 0x200D sim-ext object with fault readback
  # and reset; in-process and Tether IO variants
  add_test(NAME tc3_mc3ptp
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/compat/tc3_mc3ptp.sh)
  set_tests_properties(tc3_mc3ptp PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # Tc3_Mc3Camming phasing e2e: absolute/relative phasing and
  # gear-in-position over a 2-axis master PV move plus halt
  # phasing; in-process and Tether IO variants
  add_test(NAME tc3_mc3cam
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/compat/tc3_mc3cam.sh)
  set_tests_properties(tc3_mc3cam PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # Tc3_NC_Camming e2e: two simulated axes, 3-point cam table
  # (master -> 2x slave), coupling while the master runs a velocity
  # move, periodic wrap, table clear, WritePt edge; in-process
  add_test(NAME tc3_nccam
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/compat/tc3_nccam.sh)
  set_tests_properties(tc3_nccam PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # tplc-motion over the Tether IO protocol e2e: the same
  # FB_MotionAxis case replayed against tether_io_motion_server
  # (SimulatedCiA402Drive, --clock sim) with TPLC_MOTION_IO set;
  # skips when the Tether server binary is unavailable
  if(TARGET tplc_tether_io)
    add_test(NAME tc2_motion_io
      COMMAND ${CMAKE_COMMAND} -E env "TETHER_DIR=${TETHER_DIR}"
        bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_motion_io.sh)
    set_tests_properties(tc2_motion_io PROPERTIES
      SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

    # same motion case over a Unix-domain Tether IO endpoint: the
    # sandboxed runtime must reach the server without AF_INET
    add_test(NAME tc2_motion_uds
      COMMAND ${CMAKE_COMMAND} -E env "TETHER_DIR=${TETHER_DIR}"
        bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_motion_uds.sh)
    set_tests_properties(tc2_motion_uds PROPERTIES
      SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

    # the MC2 command wrappers driving the remote DS402 drive over
    # Tether IO; same case and mask as the in-process variant
    add_test(NAME tc2_mc2_motion_io
      COMMAND ${CMAKE_COMMAND} -E env "TETHER_DIR=${TETHER_DIR}"
        bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_mc2_motion_io.sh)
    set_tests_properties(tc2_mc2_motion_io PROPERTIES
      SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

    # the tranche-4 MC2 wrappers (modulo/override/params/state)
    # driving the remote DS402 drive over Tether IO
    add_test(NAME tc2_mc2_modulo_io
      COMMAND ${CMAKE_COMMAND} -E env "TETHER_DIR=${TETHER_DIR}"
        bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_mc2_modulo_io.sh)
    set_tests_properties(tc2_mc2_modulo_io PROPERTIES
      SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

    # the tranche-5 MC2 wrappers (2-axis gear coupling + touch probe)
    # driving the remote DS402 drive fleet over Tether IO
    add_test(NAME tc2_mc2_gear_io
      COMMAND ${CMAKE_COMMAND} -E env "TETHER_DIR=${TETHER_DIR}"
        bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_mc2_gear_io.sh)
    set_tests_properties(tc2_mc2_gear_io PROPERTIES
      SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

    # the MC_AbortTrigger/MC_TouchProbe probe-abort flag (drive
    # object 0x2001 -> mc.<slave>.2001 param) over Tether IO
    add_test(NAME tc2_mc2_probe_io
      COMMAND ${CMAKE_COMMAND} -E env "TETHER_DIR=${TETHER_DIR}"
        bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_mc2_probe_io.sh)
    set_tests_properties(tc2_mc2_probe_io PROPERTIES
      SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

    # the Tc2_NCI channel-interpolation surface (3-axis CSP line
    # move) driving the remote DS402 drive fleet over Tether IO
    add_test(NAME tc2_nci_io
      COMMAND ${CMAKE_COMMAND} -E env "TETHER_DIR=${TETHER_DIR}"
        bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_nci_io.sh)
    set_tests_properties(tc2_nci_io PROPERTIES
      SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

    # the Tc3_NC_Camming surface (cam-table coupling driving the
    # remote DS402 drive fleet over Tether IO)
    add_test(NAME tc3_nccam_io
      COMMAND ${CMAKE_COMMAND} -E env "TETHER_DIR=${TETHER_DIR}"
        bash ${CMAKE_SOURCE_DIR}/tests/compat/tc3_nccam_io.sh)
    set_tests_properties(tc3_nccam_io PROPERTIES
      SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

    # the Tc2_NCI G-code channel over Tether IO: FB_Itp* wrappers
    # drive the server's nc.* channel (Tether-owned interpreter +
    # motion planner streaming CSP to the drive fleet)
    add_test(NAME tc2_nci_gcode_io
      COMMAND ${CMAKE_COMMAND} -E env "TETHER_DIR=${TETHER_DIR}"
        bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_nci_gcode_io.sh)
    set_tests_properties(tc2_nci_gcode_io PROPERTIES
      SKIP_RETURN_CODE 77 TIMEOUT 180 RESOURCE_LOCK plc_scan)

    # the OPC UA client surface (C7): FB_UA_* wrappers drive a real
    # open62541 session against the server's --opcua endpoint —
    # connect/status/read/write/ns-index/disconnect
    add_test(NAME tc2_opcua_io
      COMMAND ${CMAKE_COMMAND} -E env "TETHER_DIR=${TETHER_DIR}"
        bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_opcua_io.sh)
    set_tests_properties(tc2_opcua_io PROPERTIES
      SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)
  endif()

  # EtherNet/IP client surface (C7): FB_Eip* wrappers drive a real
  # explicit-messaging session against tests/compat/eip_adapter_fake.py
  # (encapsulation + CIP Get/Set_Attribute_Single) — register,
  # identity, attribute r/w, disconnect
  add_test(NAME tc2_eip_io
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_eip_io.sh)
  set_tests_properties(tc2_eip_io PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # IEC 61850 client surface (C7): FB_Iec61850* wrappers drive a real
  # MMS session against iec61850_ied_fake (a libiec61850 IedServer with
  # a tetherIEDtetherTestLD/LLN0 model) — associate, status, read,
  # write-error path, name-list, disconnect.  The test needs the fake
  # target, which only exists when libiec61850 is on — otherwise the
  # script's own exit-77 skip handles the missing-binary case.
  if(TARGET iec61850_ied_fake)
    add_test(NAME tc2_iec61850_io
      COMMAND ${CMAKE_COMMAND} -E env
        "IEC61850_FAKE=$<TARGET_FILE:iec61850_ied_fake>"
        "BUILD=$<TARGET_FILE_DIR:tether-plc>"
        bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_iec61850_io.sh)
    set_tests_properties(tc2_iec61850_io PROPERTIES
      SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

    # RCB tranche: GetRCBValues/SetRCBValues + dchg InformationReport
    # reception over the same fake IED (measds + measurcb URCB)
    add_test(NAME tc2_iec61850_rcb_io
      COMMAND ${CMAKE_COMMAND} -E env
        "IEC61850_FAKE=$<TARGET_FILE:iec61850_ied_fake>"
        "BUILD=$<TARGET_FILE_DIR:tether-plc>"
        bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_iec61850_rcb_io.sh)
    set_tests_properties(tc2_iec61850_rcb_io PROPERTIES
      SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

    # Buffered-RCB tranche: $BR$ ref, PurgeBuf while disabled
    add_test(NAME tc2_iec61850_brcb_io
      COMMAND ${CMAKE_COMMAND} -E env
        "IEC61850_FAKE=$<TARGET_FILE:iec61850_ied_fake>"
        "BUILD=$<TARGET_FILE_DIR:tether-plc>"
        bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_iec61850_brcb_io.sh)
    set_tests_properties(tc2_iec61850_brcb_io PROPERTIES
      SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

    # Controllable-object tranche: SWI1 BSC (SBO normal + cancel) —
    # select/operate/cancel with CommandTermination events
    add_test(NAME tc2_iec61850_ctl_io
      COMMAND ${CMAKE_COMMAND} -E env
        "IEC61850_FAKE=$<TARGET_FILE:iec61850_ied_fake>"
        "BUILD=$<TARGET_FILE_DIR:tether-plc>"
        bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_iec61850_ctl_io.sh)
    set_tests_properties(tc2_iec61850_ctl_io PROPERTIES
      SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

    # Data-set tranche: measds directory + ReadDataSet values
    add_test(NAME tc2_iec61850_ds_io
      COMMAND ${CMAKE_COMMAND} -E env
        "IEC61850_FAKE=$<TARGET_FILE:iec61850_ied_fake>"
        "BUILD=$<TARGET_FILE_DIR:tether-plc>"
        bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_iec61850_ds_io.sh)
    set_tests_properties(tc2_iec61850_ds_io PROPERTIES
      SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)
  endif()

  # MQTT client surface (C7): FB_IotMqtt* wrappers drive a real
  # MQTT 3.1.1 session against the python fake broker
  # (mqtt_broker_fake.py — CONNECT/CONNACK/SUBACK/PUBLISH-echo) —
  # connect/subscribe/publish/echo/disconnect
  add_test(NAME tc2_mqtt_io
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_mqtt_io.sh)
  set_tests_properties(tc2_mqtt_io PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # FB_IotMqttMessageQueue: pump -> FIFO dequeue -> reset over the
  # same python fake broker
  add_test(NAME tc2_mqtt_queue_io
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_mqtt_queue_io.sh)
  set_tests_properties(tc2_mqtt_queue_io PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # MQTT over TLS: fake broker --tls mode + self-signed cert;
  # conn1 skips verification, conn2 verifies via TlsCaFile
  add_test(NAME tc2_mqtt_tls_io
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_mqtt_tls_io.sh)
  set_tests_properties(tc2_mqtt_tls_io PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # exponential backoff: fake broker self-bounces client conns
  # after the trigger publish; host watchdog must reconnect
  add_test(NAME tc2_mqtt_backoff_io
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_mqtt_backoff_io.sh)
  set_tests_properties(tc2_mqtt_backoff_io PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 180 RESOURCE_LOCK plc_scan)

  # MQTT 5.0 client e2e: FB_IotMqtt5Client connect properties +
  # v5 SUBACK/PUBLISH/UNSUBACK framing against the fake broker
  add_test(NAME tc2_mqtt5_io
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_mqtt5_io.sh)
  set_tests_properties(tc2_mqtt5_io PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # MQTT5 request/response: broker --responder answers correlated
  # publishes; FB_IotMqtt5RequestResponse matches the reply
  add_test(NAME tc2_mqtt5_req_io
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_mqtt5_req_io.sh)
  set_tests_properties(tc2_mqtt5_req_io PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # PfwLib_Processing TcTvA alarm queue (TF8540): FB_TcTvAMsgQueue
  # append/reactivate/query/deactivate/gc/clear-signal/clear-pending/
  # update-time/unknown-cmd over the sim
  add_test(NAME tc2_pfwlib_io
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_pfwlib_io.sh)
  set_tests_properties(tc2_pfwlib_io PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 60 RESOURCE_LOCK plc_scan)

  # Tc3_EtherCATExtSync: FB_EcExtSyncExtTimes/FB_EcExtSyncIsSynchronized
  # over tplc-ecsync (Tether IO ec.dc.* params); positive + no-endpoint
  # replays against tether_io_motion_server
  add_test(NAME tc3_ecsync_io
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      bash ${CMAKE_SOURCE_DIR}/tests/compat/tc3_ecsync_io.sh)
  set_tests_properties(tc3_ecsync_io PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 90 RESOURCE_LOCK plc_scan)

  # same EC-sync case over a Unix-domain Tether IO endpoint
  add_test(NAME tc3_ecsync_uds
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      bash ${CMAKE_SOURCE_DIR}/tests/compat/tc3_ecsync_uds.sh)
  set_tests_properties(tc3_ecsync_uds PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 90 RESOURCE_LOCK plc_scan)

  # Tc3_EtherCATDiag: FB_CoE_DiagHistory_Read over tplc-ecdiag (Tether
  # IO ec.coediag.* params); read/ack/per-slave counts against
  # tether_io_motion_server
  add_test(NAME tc3_ecdiag_io
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      bash ${CMAKE_SOURCE_DIR}/tests/compat/tc3_ecdiag_io.sh)
  set_tests_properties(tc3_ecdiag_io PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 90 RESOURCE_LOCK plc_scan)

  # Tc2_Drive: SoE wrappers over tplc-soe (Tether IO ec.soe.* params)
  # plus SimplePlcMotion CoE/SoE enable+velocity on a simulated
  # CiA402 axis; read/diag/password/cmd-ctrl/exec/error/reset/AX5000
  # against tether_io_motion_server
  add_test(NAME tc2_drive_io
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_drive_io.sh)
  set_tests_properties(tc2_drive_io PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 90 RESOURCE_LOCK plc_scan)

  # Tc2_MC2_Drive: Beckhoff-general/CoE OD blocks (0x2002..0x2009 sim
  # ext objects), SoE wrappers over tplc-soe, AX5000/AX8000/EL72xx
  # variants and MC_GearInVelo/MC_GearInPos over Tether IO
  add_test(NAME tc2_mc2_drive_io
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_mc2_drive_io.sh)
  set_tests_properties(tc2_mc2_drive_io PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # Tc2_NcFifoAxes over Tether IO: the fifo.* channel params drive
  # rows onto the remote CiA402 fleet's 0x607A targets on the
  # mc.time drive clock
  add_test(NAME tc2_ncfifoaxes_io
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_ncfifoaxes_io.sh)
  set_tests_properties(tc2_ncfifoaxes_io PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # Tc2_NcKinematicTransformation over Tether IO: the kin.* params
  # run the same transforms on the remote server's FK models
  add_test(NAME tc2_nckin_io
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_nckin_io.sh)
  set_tests_properties(tc2_nckin_io PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # Tc3_MC2_AdvancedHoming over Tether IO: same homing sequences
  # against the remote CiA402 fleet; pos limits go through the
  # 0x200A/0x200B/0x200C sim-ext objects since IO axis create does
  # not carry the config struct
  add_test(NAME tc3_mc2_ah_io
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      bash ${CMAKE_SOURCE_DIR}/tests/compat/tc3_mc2_ah_io.sh)
  set_tests_properties(tc3_mc2_ah_io PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 300 RESOURCE_LOCK plc_scan)

  add_test(NAME tc3_mc3ptp_io
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/compat/tc3_mc3ptp_io.sh)
  set_tests_properties(tc3_mc3ptp_io PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 180 RESOURCE_LOCK plc_scan)

  add_test(NAME tc3_mc3cam_io
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/compat/tc3_mc3cam_io.sh)
  set_tests_properties(tc3_mc3cam_io PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 180 RESOURCE_LOCK plc_scan)

  # Tc3_Mc3Camming cam-table e2e: FB_CamTable object +
  # MC_CamTableSelect/CamIn/CamScaling/ReadCamInfo/CamRemove over
  # the tplc-cam service; in-process and Tether IO variants
  add_test(NAME tc3_mc3camtbl
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/compat/tc3_mc3camtbl.sh)
  set_tests_properties(tc3_mc3camtbl PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)
  add_test(NAME tc3_mc3camtbl_io
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/compat/tc3_mc3camtbl_io.sh)
  set_tests_properties(tc3_mc3camtbl_io PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 180 RESOURCE_LOCK plc_scan)

  # Tc3_McCoordinatedMotion group stop/halt e2e: MC_GroupStop
  # (PV ramp) and MC_GroupHalt (immediate) over real moving axes;
  # in-process and Tether IO variants
  add_test(NAME tc3_mcgroup_stop
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/compat/tc3_mcgroup_stop.sh)
  set_tests_properties(tc3_mcgroup_stop PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)
  add_test(NAME tc3_mcgroup_stop_io
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/compat/tc3_mcgroup_stop_io.sh)
  set_tests_properties(tc3_mcgroup_stop_io PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 180 RESOURCE_LOCK plc_scan)

  # Tc3_McCoordinatedMotion path e2e: MC_MoveLinearAbsolutePreparation
  # /MC_DwellTimePreparation/MC_MoveDirectPreparation build a 3-segment
  # path in tplc-path and MC_MovePath streams 0x607A CSP targets to
  # both group members; in-process and Tether IO variants
  add_test(NAME tc3_mcpath
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/compat/tc3_mcpath.sh)
  set_tests_properties(tc3_mcpath PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)
  add_test(NAME tc3_mcpath_io
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/compat/tc3_mcpath_io.sh)
  set_tests_properties(tc3_mcpath_io PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 180 RESOURCE_LOCK plc_scan)

  # OCPP-J client surface (C7): FB_Ocpp* wrappers drive a real
  # WebSocket+JSON-RPC session against the python CSMS fake
  # (ocpp_csms_fake.py — WS upgrade + OCPP-J echo) —
  # connect/call/result/disconnect
  add_test(NAME tc2_ocpp_io
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_ocpp_io.sh)
  set_tests_properties(tc2_ocpp_io PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # AES70/OCA client surface (C7): FB_Aes70* wrappers drive a real
  # OSCP+OCP session against the python device fake
  # (aes70_device_fake.py — OCP1 frames + OcaResponse echo) —
  # connect/keepalive/call/response/disconnect
  add_test(NAME tc2_aes70_io
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_aes70_io.sh)
  set_tests_properties(tc2_aes70_io PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # DMX512 output surface (C7 building buses): FB_Dmx* wrappers
  # emit a real DMX512 frame over an opt-in PTY fake
  # (dmx_rx_fake.py) — open/set/send/status/close
  add_test(NAME tc2_dmx_io
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_dmx_io.sh)
  set_tests_properties(tc2_dmx_io PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # wired M-Bus master over PTY slave fake (C7 building buses)
  add_test(NAME tc2_mbus_io
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_mbus_io.sh)
  set_tests_properties(tc2_mbus_io PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # wired EnOcean ESP3 transceiver over PTY fake (C7 building
  # buses): open/send radio/receive radio/PTM decode/close
  add_test(NAME tc2_enocean_io
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_enocean_io.sh)
  set_tests_properties(tc2_enocean_io PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # wired GENIbus master over PTY slave fake (C7 building buses):
  # open/ping/get/apdu/close at 9600 8E1
  add_test(NAME tc2_genibus_io
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_genibus_io.sh)
  set_tests_properties(tc2_genibus_io PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # Tc2_BABasic building-automation blocks (C7): pure-ST
  # scale/threshold/click/ramp/light/dimmer/blind/demand/
  # scheduler/scenes
  add_test(NAME tc2_babasic_io
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_babasic_io.sh)
  set_tests_properties(tc2_babasic_io PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # Tc2_HVAC pure-ST HVAC blocks (C7): analog/actuators/pumps/
  # mux/redundancy/2-point+step+PID ctrl/heating curve/alarm/
  # anti-blocking/blink/BAR primitives
  add_test(NAME tc2_hvac_io
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_hvac_io.sh)
  set_tests_properties(tc2_hvac_io PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # wired MP-Bus master over PTY slave fake (C7 building buses):
  # open/damper-sp/actual-pos/cmv/close at 9600 8N1
  add_test(NAME tc2_mpbus_io
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_mpbus_io.sh)
  set_tests_properties(tc2_mpbus_io PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # Tc3_BA_Common/Tc3_BA2_Common pure-ST surface: time helpers,
  # COV trigger, ramp/limit, 2-point switches, PID, sequence
  # controller, dynamic array, edge detector
  add_test(NAME tc3_ba_common_io
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      bash ${CMAKE_SOURCE_DIR}/tests/compat/tc3_ba_common_io.sh)
  set_tests_properties(tc3_ba_common_io PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # Tc3_DynamicMemory (C-stdlib): tplc-dynmem bounded arena —
  # alloc/write/read/realloc/dealloc + counters
  add_test(NAME tc3_dynmem_io
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      bash ${CMAKE_SOURCE_DIR}/tests/compat/tc3_dynmem_io.sh)
  set_tests_properties(tc3_dynmem_io PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # Tc3_EventLogger (C-stdlib): tplc-eventlog bounded journal —
  # message send, alarm raise/clear/confirm, query, stats
  add_test(NAME tc3_eventlog_io
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      bash ${CMAKE_SOURCE_DIR}/tests/compat/tc3_eventlog_io.sh)
  set_tests_properties(tc3_eventlog_io PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # Tc3_JsonXml (C-stdlib): pure-ST flat-JSON writer/reader —
  # object build, shape checks, member read-back
  add_test(NAME tc3_jsonxml_io
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      bash ${CMAKE_SOURCE_DIR}/tests/compat/tc3_jsonxml_io.sh)
  set_tests_properties(tc3_jsonxml_io PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # Tc2_Database/Tc3_Database (C7 connectivity): tplc-db SQLite
  # service — open/create/insert/select/error/close. Only registered
  # when sqlite3 dev files were found (service compiles inert otherwise).
  if(TPLC_SQLITE3_LIBRARY AND TPLC_SQLITE3_INCLUDE_DIR)
    add_test(NAME tc3_database_io
      COMMAND ${CMAKE_COMMAND} -E env
        "BUILD=$<TARGET_FILE_DIR:tether-plc>"
        bash ${CMAKE_SOURCE_DIR}/tests/compat/tc3_database_io.sh)
    set_tests_properties(tc3_database_io PROPERTIES
      SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)
  endif()

  # Tc2_XmlDataSrv (C7 connectivity): tplc-xmlsrv file-backed XML
  # value store — write/read/ByName/missing-key/obfuscation
  add_test(NAME tc3_xmlsrv_io
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      bash ${CMAKE_SOURCE_DIR}/tests/compat/tc3_xmlsrv_io.sh)
  set_tests_properties(tc3_xmlsrv_io PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # Tc2_RFID (C7 connectivity): transparent reader transport over
  # tplc-serial — open/READ/tag-received/close on a PTY reader fake
  add_test(NAME tc2_rfid_io
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_rfid_io.sh)
  set_tests_properties(tc2_rfid_io PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # Tc2_DataExchange (C-stdlib): by-name symbol access over
  # tplc-sym — read/write, typed writers, delta, watchdog
  add_test(NAME tc2_dataexchange_io
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_dataexchange_io.sh)
  set_tests_properties(tc2_dataexchange_io PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # Tc3_PlcTestFramework (C-system): PLC-side test framework —
  # assertions, step control, prep block, suite aggregation
  add_test(NAME tc3_plctest_io
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      bash ${CMAKE_SOURCE_DIR}/tests/compat/tc3_plctest_io.sh)
  set_tests_properties(tc3_plctest_io PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # Tc2_IoFunctions general FBs (C-stdlib): box/device enumeration
  # over the package variable table — name<->addr, device name,
  # documented reset refusal
  add_test(NAME tc2_iofunctions_io
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_iofunctions_io.sh)
  set_tests_properties(tc2_iofunctions_io PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # Tc2_Filter measurement/control surface (C8): FB_Limit/PT1/PID/
  # Average/Ramp pure-ST blocks — clamp/lag/track/average/slew
  add_test(NAME tc2_filter_io
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_filter_io.sh)
  set_tests_properties(tc2_filter_io PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # PackML state machine surface (C8): FB_PackML ISA-TR88 unit
  # states — idle/execute/hold/abort/clear transitions
  add_test(NAME tc2_packml_io
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_packml_io.sh)
  set_tests_properties(tc2_packml_io PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # ControllerToolbox surface (C8): hysteresis/two-position/
  # deadtime/statistics/pwm pure-ST blocks
  add_test(NAME tc2_ctb_io
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_ctb_io.sh)
  set_tests_properties(tc2_ctb_io PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # TempController surface (C8): FB_TempController PID + PWM +
  # sensor filter temperature loop
  add_test(NAME tc2_tc_io
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_tc_io.sh)
  set_tests_properties(tc2_tc_io PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # Weighing surface (C8): FB_Weigh tare/net/stable/dosing
  add_test(NAME tc2_weighing_io
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_weighing_io.sh)
  set_tests_properties(tc2_weighing_io PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # PowerMonitoring surface (C8): FB_PowerMonitor RMS/P/S/Q/PF/
  # energy metering (Newton's sqrt)
  add_test(NAME tc2_pm_io
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_pm_io.sh)
  set_tests_properties(tc2_pm_io PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # SPA surface (C8): peak/envelope/dft-bin/xcorr signal analysis
  add_test(NAME tc2_spa_io
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_spa_io.sh)
  set_tests_properties(tc2_spa_io PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # CM surface (C8): FuncGen/LinInterp/CamProfile curve/math
  add_test(NAME tc2_cm_io
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_cm_io.sh)
  set_tests_properties(tc2_cm_io PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # QRC surface (C8): EAN-13/UPC-A check-digit validation
  add_test(NAME tc2_qrc_io
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_qrc_io.sh)
  set_tests_properties(tc2_qrc_io PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # Plastic surface (C8): FB_PlasticShot fill/pack/hold/complete
  add_test(NAME tc2_plastic_io
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      bash ${CMAKE_SOURCE_DIR}/tests/compat/tc2_plastic_io.sh)
  set_tests_properties(tc2_plastic_io PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # T4 engines (C9): speech/ML honest engine-absent + pure-ST sims
  add_test(NAME tc3_speech_io
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      bash ${CMAKE_SOURCE_DIR}/tests/compat/tc3_speech_io.sh)
  set_tests_properties(tc3_speech_io PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)
  add_test(NAME tc3_mll_io
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      bash ${CMAKE_SOURCE_DIR}/tests/compat/tc3_mll_io.sh)
  set_tests_properties(tc3_mll_io PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)
  add_test(NAME tc3_analytics_io
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      bash ${CMAKE_SOURCE_DIR}/tests/compat/tc3_analytics_io.sh)
  set_tests_properties(tc3_analytics_io PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)
  add_test(NAME tc3_vision_io
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      bash ${CMAKE_SOURCE_DIR}/tests/compat/tc3_vision_io.sh)
  set_tests_properties(tc3_vision_io PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)
  add_test(NAME tc3_robotics_io
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      bash ${CMAKE_SOURCE_DIR}/tests/compat/tc3_robotics_io.sh)
  set_tests_properties(tc3_robotics_io PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # REFERENCE TO: online change must warn and reset, never copy
  add_test(NAME ref_migration
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      bash ${CMAKE_SOURCE_DIR}/tests/online_change/ref_migration.sh)
  set_tests_properties(ref_migration PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 60 RESOURCE_LOCK plc_scan)

  add_test(NAME flight_recorder
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      bash ${CMAKE_SOURCE_DIR}/tests/fault/flight_recorder.sh)
  set_tests_properties(flight_recorder PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 60 RESOURCE_LOCK plc_scan)

  # error-path conformance (Appendix L): induced TPLC_E_* codes across
  # protocol frames, ctl ops, module stubs, package + image mutations
  add_test(NAME error_paths
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      bash ${CMAKE_SOURCE_DIR}/tests/scan/error_paths.sh)
  set_tests_properties(error_paths PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 60 RESOURCE_LOCK plc_scan)

  # object dictionary (doc 16 §7): LIST/READ/WRITE + entry authz
  add_test(NAME od_surface COMMAND bash
    ${CMAKE_SOURCE_DIR}/tests/scan/od_surface.sh
    $<TARGET_FILE:tether-plc> $<TARGET_FILE:tplc-image>
    ${CMAKE_BINARY_DIR}/tplc-ctl $<TARGET_FILE:stub_v1>)
  set_tests_properties(od_surface PROPERTIES
    SKIP_RETURN_CODE 77 RESOURCE_LOCK plc_scan)

  # sim vectors (doc 14 §3.1): replay the oracle corpus through
  # tether-plc-sim incl. named field expectations via ctl DBG_READ
  add_test(NAME sim_vectors
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      python3 ${CMAKE_SOURCE_DIR}/tests/sim/vector_run.py)
  set_tests_properties(sim_vectors PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 180 RESOURCE_LOCK plc_scan)

  # shadow-run vectors: load/compare/promote through the real runtime
  # (--scan) with the L1 interpreter as the oracle leg
  add_test(NAME sim_shadow
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      python3 ${CMAKE_SOURCE_DIR}/tests/sim/vector_run.py
      --vectors ${CMAKE_SOURCE_DIR}/tools/oracle/corpus/vectors_shadow.jsonl)
  set_tests_properties(sim_shadow PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 180 RESOURCE_LOCK plc_scan)

  # doc 19 §7.1: a shadowed active produces byte-identical %Q to a
  # solo run on the same tape
  add_test(NAME shadow_bitidentical
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/shadow/bitidentical.sh)
  set_tests_properties(shadow_bitidentical PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK plc_scan)

  # no-alloc property (doc 14 §5): LD_PRELOAD counter — steady-state
  # scans must not hit the heap
  add_test(NAME no_alloc
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/runtime/no_alloc.sh)
  set_tests_properties(no_alloc PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 60 RESOURCE_LOCK plc_scan)

  # sanitizer passes (doc 14 §5): ASan+UBSan conformance, TSan on the
  # seqlock image protocol — builds dedicated build-san-* trees
  add_test(NAME sanitizers
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/sanitizers.sh)
  set_tests_properties(sanitizers PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 600)

  # differential fuzz vs the matiec oracle (doc 14 §3): downloads and
  # builds iec2c into a cache outside the repo on first run (subprocess
  # oracle only — never linked or vendored)
  add_test(NAME matiec_fuzz
    COMMAND bash -c
      "bash ${CMAKE_SOURCE_DIR}/tools/oracle-matiec/ensure_matiec.sh >/dev/null \
       || exit 77; \
       python3 ${CMAKE_SOURCE_DIR}/tools/oracle-matiec/diff_fuzz.py")
  set_tests_properties(matiec_fuzz PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 900)

  # EtherCAT fleet e2e: TetherPLC master + PLC against the emulated
  # Beckhoff chain (Tether submodule's beckhoff_slave_chain over UDP or a
  # veth pair); Tether IO stimuli/observations on both endpoints
  if(TARGET tplc-ec-pump AND TARGET tplc-io-cli)
    add_test(NAME ec_fleet_e2e
      COMMAND ${CMAKE_COMMAND} -E env
        "BUILD=$<TARGET_FILE_DIR:tether-plc>"
        bash ${CMAKE_SOURCE_DIR}/tests/ec/fleet_e2e.sh)
    set_tests_properties(ec_fleet_e2e PROPERTIES
      SKIP_RETURN_CODE 77 TIMEOUT 240 RESOURCE_LOCK plc_scan)
    add_test(NAME ec_complex_layout_e2e
      COMMAND ${CMAKE_COMMAND} -E env
        "BUILD=$<TARGET_FILE_DIR:tether-plc>"
        bash ${CMAKE_SOURCE_DIR}/tests/ec/complex_layout_e2e.sh)
    set_tests_properties(ec_complex_layout_e2e PROPERTIES
      SKIP_RETURN_CODE 77 TIMEOUT 90 RESOURCE_LOCK plc_scan)
    # VoE vendor-mailbox e2e: ec.voe.* params + FB_EcVoe* ST wrappers
    # against the emulated fleet's VoE handler (UDP)
    add_test(NAME ec_voe_e2e
      COMMAND ${CMAKE_COMMAND} -E env
        "BUILD=$<TARGET_FILE_DIR:tether-plc>"
        bash ${CMAKE_SOURCE_DIR}/tests/ec/voe_e2e.sh)
    set_tests_properties(ec_voe_e2e PROPERTIES
      SKIP_RETURN_CODE 77 TIMEOUT 240 RESOURCE_LOCK plc_scan)
    # EoE Ethernet-tunneling e2e: ec.eoe.* params + FB_EcEoe* ST
    # wrappers against the emulated fleet's EoE handler (UDP)
    add_test(NAME ec_eoe_e2e
      COMMAND ${CMAKE_COMMAND} -E env
        "BUILD=$<TARGET_FILE_DIR:tether-plc>"
        bash ${CMAKE_SOURCE_DIR}/tests/ec/eoe_e2e.sh)
    set_tests_properties(ec_eoe_e2e PROPERTIES
      SKIP_RETURN_CODE 77 TIMEOUT 240 RESOURCE_LOCK plc_scan)
    # AoE ADS-over-mailbox e2e: ec.aoe.* params + FB_EcAoe* ST
    # wrappers against the emulated fleet's AoE handler (UDP)
    add_test(NAME ec_aoe_e2e
      COMMAND ${CMAKE_COMMAND} -E env
        "BUILD=$<TARGET_FILE_DIR:tether-plc>"
        bash ${CMAKE_SOURCE_DIR}/tests/ec/aoe_e2e.sh)
    set_tests_properties(ec_aoe_e2e PROPERTIES
      SKIP_RETURN_CODE 77 TIMEOUT 240 RESOURCE_LOCK plc_scan)
    # Same scenario over raw L2 frames on a veth pair (EC_IFACE mode);
    # skips when runec/ip or CAP_NET_ADMIN is unavailable
    add_test(NAME ec_fleet_e2e_veth
      COMMAND ${CMAKE_COMMAND} -E env
        "BUILD=$<TARGET_FILE_DIR:tether-plc>"
        "EC_IFACE=veth-tplc-ec"
        bash ${CMAKE_SOURCE_DIR}/tests/ec/fleet_e2e.sh)
    set_tests_properties(ec_fleet_e2e_veth PROPERTIES
      SKIP_RETURN_CODE 77 TIMEOUT 240 RESOURCE_LOCK plc_scan)
    # Multi-bus: one PLC spanning two EtherCAT segments — per-bus pump
    # + simdir subdir, pdo=<bus>/<endpoint> qualified channels
    add_test(NAME ec_multi_bus_e2e
      COMMAND ${CMAKE_COMMAND} -E env
        "BUILD=$<TARGET_FILE_DIR:tether-plc>"
        bash ${CMAKE_SOURCE_DIR}/tests/ec/multi_bus_e2e.sh)
    set_tests_properties(ec_multi_bus_e2e PROPERTIES
      SKIP_RETURN_CODE 77 TIMEOUT 240 RESOURCE_LOCK plc_scan)
    # Serve-level multi-bus: bus_save/bus_start/bus_list/bus_scan/
    # bus_stop/bus_delete meta-ops managing per-bus pump children,
    # namespaced artifacts + merged catalog (UDP, unprivileged)
    add_test(NAME ec_serve_multi_bus_e2e
      COMMAND ${CMAKE_COMMAND} -E env
        "BUILD=$<TARGET_FILE_DIR:tether-plc>"
        bash ${CMAKE_SOURCE_DIR}/tests/ec/serve_multi_bus_e2e.sh)
    set_tests_properties(ec_serve_multi_bus_e2e PROPERTIES
      SKIP_RETURN_CODE 77 TIMEOUT 300 RESOURCE_LOCK plc_scan)
    # Serve-level Discovery e2e over a real veth pair: iface_list,
    # bus_scan meta-ops + /bus artifacts, then the full cyclic
    # fleet_e2e as phase two. Skips without CAP_NET_ADMIN/CAP_NET_RAW.
    add_test(NAME ec_serve_raw_e2e
      COMMAND ${CMAKE_COMMAND} -E env
        "BUILD=$<TARGET_FILE_DIR:tether-plc>"
        bash ${CMAKE_SOURCE_DIR}/tests/ec/serve_raw_e2e.sh)
    set_tests_properties(ec_serve_raw_e2e PROPERTIES
      SKIP_RETURN_CODE 77 TIMEOUT 300 RESOURCE_LOCK plc_scan)
    # In-process architecture: the PLC owns cyclic EtherCAT for udp
    # slave-chain links — direct bridge-driven proof (no serve)
    add_test(NAME ec_inprocess_udp_e2e
      COMMAND ${CMAKE_COMMAND} -E env
        "BUILD=$<TARGET_FILE_DIR:tether-plc>"
        bash ${CMAKE_SOURCE_DIR}/tests/ec/inprocess_udp_e2e.sh)
    set_tests_properties(ec_inprocess_udp_e2e PROPERTIES
      SKIP_RETURN_CODE 77 TIMEOUT 300 RESOURCE_LOCK plc_scan)
    # Serve-supervised in-process e2e: deploy through the ws meta-ops,
    # bridge --skip-pdo all, plc --ec-buses, data cycle + lifecycle
    add_test(NAME ec_serve_inprocess_e2e
      COMMAND ${CMAKE_COMMAND} -E env
        "BUILD=$<TARGET_FILE_DIR:tether-plc>"
        bash ${CMAKE_SOURCE_DIR}/tests/ec/serve_inprocess_e2e.sh)
    set_tests_properties(ec_serve_inprocess_e2e PROPERTIES
      SKIP_RETURN_CODE 77 TIMEOUT 300 RESOURCE_LOCK plc_scan)
  endif()

  # determinism contract (doc 14 §2): same input sequence twice must
  # give identical traces at both legs
  add_test(NAME sim_determinism
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      python3 ${CMAKE_SOURCE_DIR}/tests/sim/vector_run.py --repeat 2)
  set_tests_properties(sim_determinism PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 300 RESOURCE_LOCK plc_scan)

  # monolith compile-time budgets: the architecture invariant is that
  # project builds never recompile runtime C++ — gate the link increment
  add_test(NAME monolith_compile_time_gate
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      bash ${CMAKE_SOURCE_DIR}/tests/perf/monolith_bench_gate.sh)
  set_tests_properties(monolith_compile_time_gate PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 300)

  # GPL quarantine scan (doc 14 §3/§4): no oracle coupling may reach
  # shipped paths
  # monolithic static-executable proofs: protocol traffic through the
  # in-process engine threads with no helper processes anywhere
  foreach(mono http mqtt modbus sockd uaad filetransport)
    add_test(NAME monolith_${mono}_inprocess
      COMMAND ${CMAKE_COMMAND} -E env
        "BUILD=$<TARGET_FILE_DIR:tether-plc>"
        bash ${CMAKE_SOURCE_DIR}/tests/monolith/${mono}_inprocess.sh)
    set_tests_properties(monolith_${mono}_inprocess PROPERTIES
      SKIP_RETURN_CODE 77 TIMEOUT 300 RESOURCE_LOCK plc_scan)
  endforeach()

  # process-restart handoff: freeze/resume state continuity across
  # executable replacement — byte-copy, MIGD migration, rollback signal
  add_test(NAME monolith_restart_handoff
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      bash ${CMAKE_SOURCE_DIR}/tests/monolith/restart_handoff.sh)
  set_tests_properties(monolith_restart_handoff PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 300 RESOURCE_LOCK plc_scan)

  add_test(NAME monolith_update_orchestration
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      bash ${CMAKE_SOURCE_DIR}/tests/monolith/update_orchestration.sh)
  set_tests_properties(monolith_update_orchestration PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 300 RESOURCE_LOCK plc_scan)

  # the architectural linchpin: in-process hot-swap + shadow in a
  # monolith — online change does NOT require process replacement
  add_test(NAME monolith_hotswap_inprocess
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      bash ${CMAKE_SOURCE_DIR}/tests/monolith/hotswap_inprocess.sh)
  set_tests_properties(monolith_hotswap_inprocess PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 300 RESOURCE_LOCK plc_scan)

  # crash recovery boots the deployed generation, not the
  # factory-embedded one (bootgen lineage mirror)
  add_test(NAME monolith_bootgen_lineage
    COMMAND ${CMAKE_COMMAND} -E env
      "BUILD=$<TARGET_FILE_DIR:tether-plc>"
      bash ${CMAKE_SOURCE_DIR}/tests/monolith/bootgen_lineage.sh)
  set_tests_properties(monolith_bootgen_lineage PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 300 RESOURCE_LOCK plc_scan)

  add_test(NAME gpl_hygiene
    COMMAND bash ${CMAKE_SOURCE_DIR}/tests/gpl_hygiene.sh)
  set_tests_properties(gpl_hygiene PROPERTIES TIMEOUT 60)

  # ST frontend robustness fuzz (doc 14 §4/§5): mutated corpus must
  # produce diagnostics, never crashers
  add_test(NAME st_fuzz
    COMMAND python3 ${CMAKE_SOURCE_DIR}/tests/frontend/st_fuzz.py)
  set_tests_properties(st_fuzz PROPERTIES
    SKIP_RETURN_CODE 77 TIMEOUT 300)
endif()
