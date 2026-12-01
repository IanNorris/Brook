function(brook_cursor_artwork python)
    set(generator "${BROOK_ROOT}/scripts/bake_cursor_artwork.py")
    add_custom_command(
        OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/cursor_artwork_data.inc"
        COMMAND "${python}" "${generator}" "${CMAKE_CURRENT_BINARY_DIR}/cursor_artwork_data.inc"
        DEPENDS "${generator}"
        COMMENT "Baking Brook cursor artwork"
        VERBATIM
    )
endfunction()
