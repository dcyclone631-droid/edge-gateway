cmake_minimum_required(VERSION 3.16)
project(edge_gateway VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
endif()

option(EDGE_SANITIZE "ASan + UBSan" OFF)
option(EDGE_TSAN     "TSan"        OFF)
option(EDGE_WERROR   "把警告当错误" OFF)

if(EDGE_SANITIZE AND EDGE_TSAN)
  message(FATAL_ERROR "EDGE_SANITIZE 与 EDGE_TSAN 不能同时开启")
endif()

add_library(edge_flags INTERFACE)
target_compile_options(edge_flags INTERFACE
  -Wall -Wextra -Wpedantic -Wshadow -Wcast-align
  -Wnon-virtual-dtor -Woverloaded-virtual)
if(EDGE_WERROR)
  target_compile_options(edge_flags INTERFACE -Werror)
endif()
if(EDGE_SANITIZE)
  target_compile_options(edge_flags INTERFACE -fsanitize=address,undefined -fno-omit-frame-pointer -g)
  target_link_options(edge_flags    INTERFACE -fsanitize=address,undefined)
endif()
if(EDGE_TSAN)
  target_compile_options(edge_flags INTERFACE -fsanitize=thread -fno-omit-frame-pointer -g)
  target_link_options(edge_flags    INTERFACE -fsanitize=thread)
endif()

find_package(Threads REQUIRED)

add_library(edge_common STATIC
  src/common/crc16.cpp
)
target_include_directories(edge_common PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(edge_common PUBLIC edge_flags Threads::Threads)

add_library(edge_serial STATIC
  src/serial/frame_parser.cpp
  src/serial/serial_port.cpp
)
target_link_libraries(edge_serial PUBLIC edge_common)

# 阶段 5：固定线程池（只依赖 std::thread，跨平台）
add_library(edge_thread STATIC
  src/thread/thread_pool.cpp
)
target_link_libraries(edge_thread PUBLIC edge_common)

if(UNIX)
  add_library(edge_ipc STATIC
    src/ipc/shm_ring.cpp
  )
  target_link_libraries(edge_ipc PUBLIC edge_common)

  add_executable(sensor_proc src/serial/sensor_main.cpp)
  target_link_libraries(sensor_proc PRIVATE edge_serial edge_ipc)

  add_executable(shm_dump src/ipc/shm_dump_main.cpp)
  target_link_libraries(shm_dump PRIVATE edge_ipc)

  add_library(edge_net STATIC
    src/net/event_loop.cpp
    src/net/connection.cpp
  )
  target_link_libraries(edge_net PUBLIC edge_common)

  add_library(edge_http STATIC
    src/http/http_parser.cpp
    src/http/http_response.cpp
    src/http/router.cpp
  )
  target_link_libraries(edge_http PUBLIC edge_common)

  add_executable(gateway_proc src/net/gateway_main.cpp)
  target_link_libraries(gateway_proc PRIVATE edge_net edge_ipc edge_http edge_thread)

  # 阶段 6：自带压测客户端（VM 上装不了 wrk，Python 客户端是瓶颈）
  add_executable(loadgen tools/loadgen.cpp)
  target_link_libraries(loadgen PRIVATE edge_flags Threads::Threads)
else()
  message(WARNING "本项目依赖 POSIX（termios/epoll/共享内存），非 UNIX 平台只构建静态库与测试")
endif()

enable_testing()

add_executable(test_crc16 tests/test_crc16.cpp)
target_link_libraries(test_crc16 PRIVATE edge_common)
add_test(NAME crc16 COMMAND test_crc16)

# 阶段 5：路由纯函数（跨平台）
add_executable(test_router tests/test_router.cpp)
target_link_libraries(test_router PRIVATE edge_http)
add_test(NAME router COMMAND test_router)

# 阶段 1：已启用
add_executable(test_frame_parser tests/test_frame_parser.cpp)
target_link_libraries(test_frame_parser PRIVATE edge_serial)
add_test(NAME frame_parser COMMAND test_frame_parser)

# 阶段 2：已启用
if(UNIX)
  add_executable(test_shm_ring tests/test_shm_ring.cpp)
  target_link_libraries(test_shm_ring PRIVATE edge_ipc)
  add_test(NAME shm_ring COMMAND test_shm_ring)

  # 阶段 3：已启用
  add_executable(test_event_loop tests/test_event_loop.cpp)
  target_link_libraries(test_event_loop PRIVATE edge_net)
  add_test(NAME event_loop COMMAND test_event_loop)

  # 阶段 4：已启用
  add_executable(test_http_parser tests/test_http_parser.cpp)
  target_link_libraries(test_http_parser PRIVATE edge_http)
  add_test(NAME http_parser COMMAND test_http_parser)

  add_executable(test_partial_write tests/test_partial_write.cpp)
  target_link_libraries(test_partial_write PRIVATE edge_net edge_http)
  add_test(NAME partial_write COMMAND test_partial_write)

  # 阶段 5：线程池 + 完成队列（completion_queue 依赖 Linux eventfd）
  add_executable(test_thread_pool tests/test_thread_pool.cpp)
  target_link_libraries(test_thread_pool PRIVATE edge_thread)
  add_test(NAME thread_pool COMMAND test_thread_pool)

  # 阶段 6：writev / two-send 字节流一致性
  add_executable(test_send_modes tests/test_send_modes.cpp)
  target_link_libraries(test_send_modes PRIVATE edge_net edge_http)
  add_test(NAME send_modes COMMAND test_send_modes)
endif()

# 阶段 7 的端到端用例是 Python（tests/e2e_pipeline.py），依赖 PTY 与真实进程，
# 不注册成 ctest，由 scripts/verify_stage7.sh 调用。


message(STATUS "构建类型: ${CMAKE_BUILD_TYPE} | sanitize=${EDGE_SANITIZE} tsan=${EDGE_TSAN} werror=${EDGE_WERROR}")
