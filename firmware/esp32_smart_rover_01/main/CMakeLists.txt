# ============================================================================
# MiRIHI Smart Rover 01 — ESP-IDF Component CMakeLists.txt (main component)
# ============================================================================

idf_component_register(
    SRCS "main.cpp"
         "../diagnostics.pb.c"
         "../pb_common.c"
         "../pb_decode.c"
         "../pb_encode.c"
    INCLUDE_DIRS "." ".."
)
