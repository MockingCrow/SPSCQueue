project(SPSCQueue LANGUAGES CXX)
cmake_minimum_required(VERSION 3.24)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
add_compile_options(-g)

add_subdirectory(rigtorp/SPSCQueue-2.0.1)

find_package(Threads REQUIRED)
add_library(spsc_queue INTERFACE)
target_sources(
  spsc_queue PUBLIC
  FILE_SET HEADERS
  BASE_DIRS include
  FILES include/SPSCQueue.h
)

include(FetchContent)
fetchcontent_declare(
  googletest
  GIT_REPOSITORY https://github.com/google/googletest.git
  GIT_TAG main
  GIT_SHALLOW TRUE
)
fetchcontent_makeavailable(googletest)

enable_testing()
add_executable(spsc_tests UT/QueueTest.cpp)
target_link_libraries(spsc_tests PRIVATE spsc_queue GTest::gtest_main)

add_executable(spsc_benchmark benchmark.cpp)
target_link_libraries(spsc_benchmark PRIVATE
  spsc_queue
  SPSCQueue::SPSCQueue
  Threads::Threads
)

include(GoogleTest)
gtest_discover_tests(spsc_tests)
