# Standalone dylib: app-scoped virtual mouse/keyboard for Claude, injected via
# DYLD_INSERT_LIBRARIES.
#
# Deliberately does NOT link against bf_intern_ghost. Doing so would give this
# dylib its own separate compiled copy of GHOST_System (including its static
# singleton pointer), completely disconnected from the copy Blender's own
# executable creates at startup -- calling GHOST_ISystem::getSystem() from here
# would just read an unset copy and return null.
#
# Instead we only use GHOST's headers for type/method declarations, and leave
# the actual symbols unresolved at build time via -undefined dynamic_lookup.
# At load time (DYLD_INSERT_LIBRARIES loads this into the same process as the
# main Blender executable) dyld resolves them against the copy already loaded
# there, so we push events into the exact GHOST_System instance Blender itself
# is running.

set(SRC
  claude_agent.cc
)

add_library(claude_dylib SHARED ${SRC})
target_include_directories(claude_dylib PRIVATE
  ${CMAKE_SOURCE_DIR}/intern/ghost
  ${CMAKE_SOURCE_DIR}/intern/guardedalloc
)
set_target_properties(claude_dylib PROPERTIES OUTPUT_NAME "claude")
target_compile_features(claude_dylib PRIVATE cxx_std_20)
target_link_options(claude_dylib PRIVATE -undefined dynamic_lookup -flat_namespace)
