# vespera_injector.exe: CreateRemoteThread(LoadLibraryW) injector + named-event
# Clean Unload trigger + module presence check. Depends on Win32 only.
add_executable(vespera_injector main.cpp)
target_link_libraries(vespera_injector PRIVATE vespera::compile_options)
set_target_properties(vespera_injector PROPERTIES FOLDER "vespera/tools")
vespera_put_in_bin(vespera_injector)
