# SimDevice (F8 S6, audit/15 §2.7): HFT_Core under Verilator as an hft::Device.

# Found from PATH (OSS CAD Suite's bin/../share/verilator), no VERILATOR_ROOT needed (audit/15 S0). Its config sets
# the VERILATOR_ROOT variable, which find_package may use as a search root (CMP0144).
if(POLICY CMP0144)
  cmake_policy(SET CMP0144 NEW)
endif()
find_package(verilator REQUIRED HINTS $ENV{VERILATOR_ROOT})

set(FW ${PROJECT_SOURCE_DIR}/../firmware)

# The sources of a .f filelist (paths relative to the list; '#' and '//' lines skipped), as firmware/tb's runner and
# the Vivado scripts read them.
function(hft_read_filelist out list)
  set(f ${FW}/filelists/${list})
  get_filename_component(dir ${f} DIRECTORY)
  file(STRINGS ${f} lines)
  set(srcs ${${out}})
  foreach(l IN LISTS lines)
    string(STRIP "${l}" l)
    if(l STREQUAL "" OR l MATCHES "^#" OR l MATCHES "^//")
      continue()
    endif()
    get_filename_component(p ${dir}/${l} ABSOLUTE)
    list(APPEND srcs ${p})
  endforeach()
  set(${out} ${srcs} PARENT_SCOPE)
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${f})
endfunction()

# The cocotb system tests' build: the RTL lists, then the assertion modules and binds (common.runner SVA_FOR), so the
# assertions fire here too; the waiver file first (generated RTL).
set(SV_SOURCES ${FW}/lint/waivers.vlt)
foreach(list common.f core.f csr.f top.f sva.f sva_core.f sva_csr.f)
  hft_read_filelist(SV_SOURCES ${list})
endforeach()

add_library(hft_sim STATIC sim_device.cpp sim_device.hpp)
target_include_directories(hft_sim PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(hft_sim PUBLIC hft_headers)
# Verilator's headers as system headers (its own code warns); the warnings on this project's source only, since
# verilate() adds the generated model's sources to this target.
target_include_directories(hft_sim SYSTEM PRIVATE ${VERILATOR_ROOT}/include ${VERILATOR_ROOT}/include/vltstd)
set_source_files_properties(sim_device.cpp PROPERTIES COMPILE_OPTIONS "${HFT_WARNINGS}")
verilate(hft_sim
  PREFIX Vhft_core
  TOP_MODULE HFT_Core
  SOURCES ${SV_SOURCES}
  # The cocotb builds' flags (common.runner) plus the --public-flat-rw cocotb's Verilator runner adds: the same
  # model, and the assertion modules' unused bind inputs stay public (no UNUSEDSIGNAL), as there.
  VERILATOR_ARGS -Wall --assert --x-assign unique --x-initial unique --public-flat-rw)
