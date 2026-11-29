idf_component_register(
    SRCS "src/radio_mode.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES audio_hub audio_playback claw_core
    REQUIRES button
)
