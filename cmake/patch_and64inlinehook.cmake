# Patches beatsaber-hook 6.4.2's And64InlineHook.cpp ARM64 PC-relative offset signedness bug:
#   ((static_cast<int32_t>(ins << msb) >> (msb + lsb - 2u)) & ~3u)
# Mixing signed int32_t with unsigned ~3u promotes the negative offset to uint32_t, which then
# zero-extends (uxtw) into int64_t instead of sign-extending (sxtw), producing +4GB SIGSEGVs
# whenever a hooked prologue contains a backward PC-relative LDR/ADR/ADRP instruction.
#
# Generates a patched copy in CMAKE_CURRENT_BINARY_DIR without modifying extern/ in place,
# ensuring identical sxtw codegen in both local builds and GitHub Actions CI.

function(cxj_patch_and64inlinehook IN_LIST_VAR OUT_LIST_VAR)
    set(_out_list "")
    set(_found_and64 FALSE)

    foreach(_src IN LISTS ${IN_LIST_VAR})
        get_filename_component(_fname "${_src}" NAME)
        if(_fname STREQUAL "And64InlineHook.cpp")
            set(_found_and64 TRUE)
            get_filename_component(_orig_dir "${_src}" DIRECTORY)
            set(_patched_dir "${CMAKE_CURRENT_BINARY_DIR}/patched_inline_hook")
            set(_patched_file "${_patched_dir}/And64InlineHook.cpp")

            file(READ "${_src}" _content)
            set(_bad_expr "(static_cast<int32_t>(ins << msb) >> (msb + lsb - 2u)) & ~3u")
            set(_fix_expr "(static_cast<int32_t>(ins << msb) >> (msb + lsb - 2u)) & ~3")

            string(REPLACE "${_bad_expr}" "${_fix_expr}" _patched_content "${_content}")
            # Also widen op_adrp lsb_bytes from int32_t to int64_t (matching op_adr) so
            # (signed_imm21 | lsb_bytes) << 12 shifts in 64-bit without 32-bit overflow.
            string(REPLACE
                "int32_t lsb_bytes     = static_cast<uint32_t>(ins << 1u) >> 30u;"
                "int64_t lsb_bytes     = static_cast<uint32_t>(ins << 1u) >> 30u;"
                _patched_content "${_patched_content}")

            # Simplify relative header include so the patched copy in build/ never depends on directory depth.
            string(REPLACE
                "#include \"../../shared/inline-hook/And64InlineHook.hpp\""
                "#include \"And64InlineHook.hpp\""
                _patched_content "${_patched_content}")

            string(FIND "${_patched_content}" "${_bad_expr}" _still_bad)
            if(NOT _still_bad EQUAL -1)
                message(FATAL_ERROR "And64InlineHook.cpp still contains unpatched '& ~3u' expression!")
            endif()

            string(REGEX MATCHALL "\\(static_cast<int32_t>\\(ins << msb\\) >> \\(msb \\+ lsb - 2u\\)\\) & ~3([^u]|$)" _fix_matches "${_patched_content}")
            list(LENGTH _fix_matches _fix_count)
            if(_fix_count LESS 3)
                message(FATAL_ERROR "And64InlineHook.cpp expected >=3 patched PC-relative '& ~3' sites, found ${_fix_count}. Upstream layout may have changed.")
            endif()

            file(MAKE_DIRECTORY "${_patched_dir}")
            set(_need_write TRUE)
            if(EXISTS "${_patched_file}")
                file(READ "${_patched_file}" _existing)
                if(_existing STREQUAL _patched_content)
                    set(_need_write FALSE)
                endif()
            endif()
            if(_need_write)
                file(WRITE "${_patched_file}" "${_patched_content}")
            endif()

            message(STATUS "Patched And64InlineHook.cpp (${_fix_count} PC-relative signedness sites -> sxtw): ${_patched_file}")
            target_include_directories(${COMPILE_ID} PRIVATE "${_orig_dir}")
            list(APPEND _out_list "${_patched_file}")
        else()
            list(APPEND _out_list "${_src}")
        endif()
    endforeach()

    if(NOT _found_and64)
        message(FATAL_ERROR "And64InlineHook.cpp not found in ${IN_LIST_VAR}; cannot verify sxtw fix!")
    endif()

    set(${OUT_LIST_VAR} "${_out_list}" PARENT_SCOPE)
endfunction()
