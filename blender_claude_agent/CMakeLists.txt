# Standalone dylib: app-scoped virtual mouse/keyboard for Claude, injected via
# DYLD_INSERT_LIBRARIES. Links directly against bf_intern_ghost so it can push
# synthetic events into Blender's own GHOST event queue.

set(SRC
  claude_agent.cc
)

set(LIB
  bf_intern_ghost
)

add_library(claude_dylib SHARED ${SRC})
target_link_libraries(claude_dylib PRIVATE ${LIB})
set_target_properties(claude_dylib PROPERTIES OUTPUT_NAME "claude")
target_compile_features(claude_dylib PRIVATE cxx_std_20)
