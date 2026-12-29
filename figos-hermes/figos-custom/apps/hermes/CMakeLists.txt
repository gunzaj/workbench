# Hermes: an app on figOS's API, plus Notes' IMA ADPCM encoder.
idf_component_register(SRCS "hermes.c" "adpcm.c" INCLUDE_DIRS "." REQUIRES figos)
