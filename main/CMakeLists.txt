file(GLOB GNUBOY_SRCS "gnuboy/*.c")

idf_component_register(
    SRCS
        "main.cpp"
       
        ${GNUBOY_SRCS}
    INCLUDE_DIRS
        "."
        "gnuboy"
)

set_source_files_properties(${GNUBOY_SRCS} PROPERTIES
    COMPILE_FLAGS "-Wno-error -Wno-implicit-function-declaration -Wno-int-conversion")