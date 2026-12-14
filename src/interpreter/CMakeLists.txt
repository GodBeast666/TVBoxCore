add_library(interpreter_obj OBJECT
    bytecode_interpreter.cpp
    spider_host.cpp
    host_snapshot.cpp
    dynamic_invoke.cpp
    instruction_set.cpp
    value.cpp
    stack_machine.cpp
    java_thread.cpp
    java_reflection.cpp
    object_heap.cpp
)

target_include_directories(interpreter_obj PUBLIC ${CMAKE_SOURCE_DIR}/src)
