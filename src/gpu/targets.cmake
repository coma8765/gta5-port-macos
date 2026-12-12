add_library(ps5_gpu STATIC src/gpu/commands.cpp src/gpu/shader/literal.cpp
    src/gpu/shader/pair.cpp src/gpu/queue.cpp)
target_include_directories(ps5_gpu PUBLIC include src)
