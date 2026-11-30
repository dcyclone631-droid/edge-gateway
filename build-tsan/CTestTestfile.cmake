# CMake generated Testfile for 
# Source directory: /home/cyclone/work/project-2
# Build directory: /home/cyclone/work/project-2/build-tsan
# 
# This file includes the relevant testing commands required for 
# testing this directory and lists subdirectories to be tested as well.
add_test(crc16 "/home/cyclone/work/project-2/build-tsan/test_crc16")
set_tests_properties(crc16 PROPERTIES  _BACKTRACE_TRIPLES "/home/cyclone/work/project-2/CMakeLists.txt;92;add_test;/home/cyclone/work/project-2/CMakeLists.txt;0;")
add_test(router "/home/cyclone/work/project-2/build-tsan/test_router")
set_tests_properties(router PROPERTIES  _BACKTRACE_TRIPLES "/home/cyclone/work/project-2/CMakeLists.txt;97;add_test;/home/cyclone/work/project-2/CMakeLists.txt;0;")
add_test(frame_parser "/home/cyclone/work/project-2/build-tsan/test_frame_parser")
set_tests_properties(frame_parser PROPERTIES  _BACKTRACE_TRIPLES "/home/cyclone/work/project-2/CMakeLists.txt;102;add_test;/home/cyclone/work/project-2/CMakeLists.txt;0;")
add_test(shm_ring "/home/cyclone/work/project-2/build-tsan/test_shm_ring")
set_tests_properties(shm_ring PROPERTIES  _BACKTRACE_TRIPLES "/home/cyclone/work/project-2/CMakeLists.txt;108;add_test;/home/cyclone/work/project-2/CMakeLists.txt;0;")
add_test(event_loop "/home/cyclone/work/project-2/build-tsan/test_event_loop")
set_tests_properties(event_loop PROPERTIES  _BACKTRACE_TRIPLES "/home/cyclone/work/project-2/CMakeLists.txt;113;add_test;/home/cyclone/work/project-2/CMakeLists.txt;0;")
add_test(http_parser "/home/cyclone/work/project-2/build-tsan/test_http_parser")
set_tests_properties(http_parser PROPERTIES  _BACKTRACE_TRIPLES "/home/cyclone/work/project-2/CMakeLists.txt;118;add_test;/home/cyclone/work/project-2/CMakeLists.txt;0;")
add_test(partial_write "/home/cyclone/work/project-2/build-tsan/test_partial_write")
set_tests_properties(partial_write PROPERTIES  _BACKTRACE_TRIPLES "/home/cyclone/work/project-2/CMakeLists.txt;122;add_test;/home/cyclone/work/project-2/CMakeLists.txt;0;")
add_test(thread_pool "/home/cyclone/work/project-2/build-tsan/test_thread_pool")
set_tests_properties(thread_pool PROPERTIES  _BACKTRACE_TRIPLES "/home/cyclone/work/project-2/CMakeLists.txt;127;add_test;/home/cyclone/work/project-2/CMakeLists.txt;0;")
