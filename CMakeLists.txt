cmake_minimum_required(VERSION 3.20.0)

list(APPEND EXTRA_ZEPHYR_MODULES
  ${CMAKE_CURRENT_SOURCE_DIR}/components/can_if
  ${CMAKE_CURRENT_SOURCE_DIR}/components/can_comm
  ${CMAKE_CURRENT_SOURCE_DIR}/components/nvm
  ${CMAKE_CURRENT_SOURCE_DIR}/components/task_manager
  ${CMAKE_CURRENT_SOURCE_DIR}/components/diag_uds
)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(ZephyrECU LANGUAGES C)

set_property(TARGET app PROPERTY C_STANDARD 17)
set_property(TARGET app PROPERTY C_STANDARD_REQUIRED ON)
target_sources(app PRIVATE src/main.c app/src/app_led.c app/src/app_diag.c app/src/app_tasks.c app/src/app_led_config.c)
target_include_directories(app PRIVATE app/include)
target_compile_options(app PRIVATE -Wall -Wextra)

# API documentation: regenerate docs/api/html with Doxygen whenever a public
# header, a documentation page or the Doxygen configuration changes. A missing
# Doxygen only warns; the firmware build never fails because of documentation.
option(ZEPHYRECU_DOCS "Generate the Doxygen API documentation in docs/api" ON)
if(ZEPHYRECU_DOCS)
  find_package(Doxygen 1.9.8 QUIET OPTIONAL_COMPONENTS dot)
  if(DOXYGEN_FOUND)
    file(GLOB zephyrecu_doc_inputs CONFIGURE_DEPENDS
      ${CMAKE_CURRENT_SOURCE_DIR}/components/*/include/*.h
      ${CMAKE_CURRENT_SOURCE_DIR}/components/can_comm/generated/*.h
      ${CMAKE_CURRENT_SOURCE_DIR}/app/include/*.h
      ${CMAKE_CURRENT_SOURCE_DIR}/docs/doxygen/*
    )
    file(GLOB_RECURSE zephyrecu_doc_pages CONFIGURE_DEPENDS
      ${CMAKE_CURRENT_SOURCE_DIR}/docs/*.md
    )
    list(FILTER zephyrecu_doc_pages EXCLUDE REGEX "/docs/api/")
    list(APPEND zephyrecu_doc_inputs ${zephyrecu_doc_pages})
    if(DOXYGEN_DOT_FOUND)
      set(zephyrecu_have_dot YES)
    else()
      set(zephyrecu_have_dot NO)
    endif()
    set(zephyrecu_doxyfile ${CMAKE_CURRENT_BINARY_DIR}/Doxyfile.zephyrecu)
    # Rewritten only when its content changes, so reconfiguring alone does not
    # rerun Doxygen.
    file(WRITE ${zephyrecu_doxyfile}.tmp
      "@INCLUDE = ${CMAKE_CURRENT_SOURCE_DIR}/docs/doxygen/Doxyfile\n"
      "HAVE_DOT = ${zephyrecu_have_dot}\n"
    )
    configure_file(${zephyrecu_doxyfile}.tmp ${zephyrecu_doxyfile} COPYONLY)
    set(zephyrecu_doc_index ${CMAKE_CURRENT_SOURCE_DIR}/docs/api/html/index.html)
    add_custom_command(
      OUTPUT ${zephyrecu_doc_index}
      COMMAND ${DOXYGEN_EXECUTABLE} ${zephyrecu_doxyfile}
      WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
      DEPENDS ${zephyrecu_doc_inputs}
              ${CMAKE_CURRENT_SOURCE_DIR}/README.md
              ${zephyrecu_doxyfile}
      COMMENT "Generating Doxygen API documentation in docs/api/html"
      VERBATIM
    )
    add_custom_target(zephyrecu_docs ALL DEPENDS ${zephyrecu_doc_index})
  else()
    message(WARNING "Doxygen >= 1.9.8 not found: API documentation in docs/api "
                    "is not generated. Install doxygen (and graphviz) or pass "
                    "-DZEPHYRECU_DOCS=OFF to silence this warning.")
  endif()
endif()
