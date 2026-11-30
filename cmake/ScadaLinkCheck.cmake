# scada_forbid_link(TARGET <target> FORBIDDEN <targets...>)
#
# Fails the configuration if <target> links any of the FORBIDDEN targets,
# directly or through any library it links, alias names resolved, and if a
# link list holds a generator expression other than `$<LINK_ONLY:...>` and
# `$<BUILD_INTERFACE:...>`, which it cannot read. It reads
# LINK_LIBRARIES and INTERFACE_LINK_LIBRARIES, so call it once every target
# is defined. Decision D-190: scada-tagd never links libscada-conf, whose
# protocols and validator must not reach the data plane's own process
# (D-81, D-160).
function(scada_forbid_link)
  cmake_parse_arguments(PARSE_ARGV 0 arg "" "TARGET" "FORBIDDEN")
  if(arg_UNPARSED_ARGUMENTS OR NOT arg_TARGET OR NOT arg_FORBIDDEN)
    message(FATAL_ERROR "scada_forbid_link: bad arguments")
  endif()
  set(forbidden "")
  foreach(name IN LISTS arg_FORBIDDEN)
    _scada_real_target(real "${name}")
    list(APPEND forbidden "${real}")
  endforeach()
  set(pending "${arg_TARGET}")
  set(seen "")
  while(pending)
    list(POP_FRONT pending current)
    _scada_real_target(current "${current}")
    if(current IN_LIST seen)
      continue()
    endif()
    list(APPEND seen "${current}")
    if(current IN_LIST forbidden)
      message(FATAL_ERROR
        "target '${arg_TARGET}' links '${current}', which it must not link")
    endif()
    if(NOT TARGET "${current}")
      continue()
    endif()
    get_target_property(type "${current}" TYPE)
    set(links "")
    if(NOT type STREQUAL "INTERFACE_LIBRARY")
      get_target_property(direct "${current}" LINK_LIBRARIES)
      if(direct)
        list(APPEND links ${direct})
      endif()
    endif()
    get_target_property(interface "${current}" INTERFACE_LINK_LIBRARIES)
    if(interface)
      list(APPEND links ${interface})
    endif()
    foreach(link IN LISTS links)
      _scada_link_target(target "${arg_TARGET}" "${link}")
      list(APPEND pending "${target}")
    endforeach()
  endwhile()
endfunction()

# The library that `link`, an entry of a link list, names in the build:
# `$<LINK_ONLY:x>` and `$<BUILD_INTERFACE:x>`, nested in any order, name x.
# Any other generator expression cannot be read here, so the check fails
# closed on it rather than skip a library it might hide (the review of
# #221, S1).
function(_scada_link_target out checked link)
  set(name "${link}")
  while(name MATCHES "^\\$<(LINK_ONLY|BUILD_INTERFACE):(.*)>$")
    set(name "${CMAKE_MATCH_2}")
  endwhile()
  if(name MATCHES "\\$<")
    message(FATAL_ERROR
      "target '${checked}' links '${link}', a generator expression the "
      "link check cannot read")
  endif()
  set(${out} "${name}" PARENT_SCOPE)
endfunction()

# The target an alias stands for, or the name itself.
function(_scada_real_target out name)
  set(real "${name}")
  if(TARGET "${name}")
    get_target_property(aliased "${name}" ALIASED_TARGET)
    if(aliased)
      set(real "${aliased}")
    endif()
  endif()
  set(${out} "${real}" PARENT_SCOPE)
endfunction()
