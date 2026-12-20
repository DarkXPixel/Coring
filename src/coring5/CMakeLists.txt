# Coring5: one static library per layer. Links go DOWNWARD only (docs/ARCHITECTURE.md,
# "Layering"). tools/check_layering.py verifies the #include graph matches.
#
#   apps -> runtime -> {handlers, proto, upstream, tls, control} -> io/net/config/routing -> mem -> base
#   (proto: http1/http1session = sans-IO; http1conn/http2/http3/l4 = connection types, depend on io)

find_package(PkgConfig REQUIRED)
pkg_check_modules(LIBURING REQUIRED IMPORTED_TARGET liburing)
find_package(Threads REQUIRED)
find_package(OpenSSL 3.0 REQUIRED COMPONENTS SSL Crypto)

set(CORING5_INCLUDE_DIR ${PROJECT_SOURCE_DIR}/include)

include(${PROJECT_SOURCE_DIR}/cmake/Coring5Warnings.cmake)

function(coring5_module name)
  cmake_parse_arguments(M "" "" "SOURCES;DEPS;SYSTEM_DEPS" ${ARGN})
  if(M_SOURCES)
    add_library(coring5_${name} STATIC ${M_SOURCES})
    set(_scope PUBLIC)
  else()
    add_library(coring5_${name} INTERFACE)
    set(_scope INTERFACE)
  endif()
  add_library(coring5::${name} ALIAS coring5_${name})
  target_include_directories(coring5_${name} ${_scope} ${CORING5_INCLUDE_DIR})
  target_compile_features(coring5_${name} ${_scope} cxx_std_23)
  if(M_SOURCES)
    coring5_enable_warnings(coring5_${name})
  endif()
  foreach(d IN LISTS M_DEPS)
    target_link_libraries(coring5_${name} ${_scope} coring5_${d})
  endforeach()
  foreach(d IN LISTS M_SYSTEM_DEPS)
    target_link_libraries(coring5_${name} ${_scope} ${d})
  endforeach()
endfunction()

# ---- foundations -------------------------------------------------------------
coring5_module(base SOURCES base/Endpoint.cpp)
coring5_module(mem  SOURCES mem/Region.cpp mem/ChunkPool.cpp mem/ChunkQueue.cpp DEPS base)

# ---- no kernel ring needed (testable anywhere) --------------------------------
coring5_module(config SOURCES config/Loader.cpp config/Diff.cpp config/Routes.cpp
                    config/RouteLoader.cpp config/CertificateLoader.cpp DEPS base)
find_package(tomlplusplus QUIET)
if(tomlplusplus_FOUND)
  target_link_libraries(coring5_config PUBLIC tomlplusplus::tomlplusplus)
endif()                     # else: <toml++/toml.hpp> from the system include path

coring5_module(obs SOURCES obs/Metrics.cpp obs/AccessLogWriter.cpp DEPS base SYSTEM_DEPS Threads::Threads)

# Sans-IO HTTP building blocks (BodyStream, Exchange, ExchangePool).
# Deliberately NO dependency on io: testable and fuzzable without a kernel ring.
coring5_module(http SOURCES http/BodyStream.cpp http/Exchange.cpp
                    http/ExchangePool.cpp http/Handlers.cpp http/StaticFile.cpp
                    http/ReverseProxy.cpp
                    DEPS base mem config)

coring5_module(tls SOURCES tls/OpenSsl.cpp tls/OpenSslAllocator.cpp
                    tls/TlsBuffers.cpp tls/TlsSession.cpp DEPS base)
target_link_libraries(coring5_tls PRIVATE OpenSSL::SSL OpenSSL::Crypto)
option(CORING5_M5_ARENA_AUDIT "Collect diagnostic TLS arena events" OFF)
if(CORING5_M5_ARENA_AUDIT)
  target_compile_definitions(coring5_tls PRIVATE CORING5_M5_ARENA_AUDIT)
endif()


# ---- io_uring layer ------------------------------------------------------------
coring5_module(io
  SOURCES io/Ring.cpp io/BufferRing.cpp io/TimerWheel.cpp io/ConnCore.cpp
  DEPS base mem config obs
  SYSTEM_DEPS PkgConfig::LIBURING)
coring5_module(upstream SOURCES upstream/UpstreamPool.cpp DEPS base config)
coring5_module(net
  SOURCES net/IdleUpstreams.cpp net/ListenSocket.cpp net/UpstreamDialer.cpp
          net/TlsTransport.cpp
  DEPS base io mem tls upstream)

# ---- protocols (sans-IO where possible) ---------------------------------------
coring5_module(proto_http1 SOURCES proto/http1/Parser.cpp proto/http1/ChunkedDecoder.cpp proto/http1/ResponseWriter.cpp DEPS base config)
coring5_module(proto_http1session SOURCES proto/http1session/ServerSession.cpp
                    DEPS base mem config http proto_http1)
coring5_module(proto_l4
  SOURCES proto/l4/EchoConn.cpp proto/l4/L4Conn.cpp
  DEPS io net upstream)
coring5_module(handlers SOURCES handlers/StaticFileRoot.cpp
                    DEPS config http io proto_http1 upstream)
# Connection types per protocol (depend on io). proto_http1 stays sans-IO.
coring5_module(proto_http1conn
  SOURCES proto/http1conn/Http1Conn.cpp proto/http1conn/FileResponder.cpp
          proto/http1conn/ProxyResponder.cpp
  DEPS io mem obs http handlers net proto_http1 proto_http1session)
coring5_module(proto_http2 SOURCES proto/http2/Http2Conn.cpp DEPS io)
coring5_module(proto_http3 SOURCES proto/http3/Http3Conn.cpp DEPS io)

# ---- runtime + control --------------------------------------------------------
coring5_module(control SOURCES control/ControlServer.cpp SYSTEM_DEPS Threads::Threads)
# Independent runtime accounting. Keep its link closure separate from the
# runtime adapters so the model can be exercised without Loader, TLS or ring.
coring5_module(runtime_memory
  SOURCES runtime/MemoryBudget.cpp runtime/MemoryPlan.cpp
  DEPS base SYSTEM_DEPS Threads::Threads)
coring5_module(runtime
  SOURCES
    runtime/Mailbox.cpp runtime/Worker.cpp runtime/WorkerGroup.cpp
    runtime/ConfigGenerations.cpp runtime/ConfigManager.cpp runtime/Daemon.cpp runtime/Limits.cpp runtime/TlsConfig.cpp
  DEPS runtime_memory handlers io net upstream http proto_l4 proto_http1conn proto_http2 proto_http3 control config obs tls
  SYSTEM_DEPS Threads::Threads)
if(CORING5_M5_ARENA_AUDIT)
  target_compile_definitions(coring5_runtime PRIVATE CORING5_M5_ARENA_AUDIT)
endif()

# ---- applications ----------------------------------------------------------------
add_executable(coringd apps/coringd/main.cpp)
target_link_libraries(coringd PRIVATE coring5_runtime)
coring5_enable_warnings(coringd)

add_executable(coringctl apps/coringctl/main.cpp)
target_compile_features(coringctl PRIVATE cxx_std_23)
coring5_enable_warnings(coringctl)

install(TARGETS coringd coringctl RUNTIME DESTINATION sbin)
