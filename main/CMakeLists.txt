idf_component_register(
    SRCS
        "app_main.cpp"
        "qjs_manager.cpp"
        "qjs_thorvg.cpp"
    PRIV_REQUIRES
        freertos
        heap
        quickjs-ng
        thorvg
    INCLUDE_DIRS
        "."
)

target_compile_features(${COMPONENT_LIB} PRIVATE cxx_std_23)
