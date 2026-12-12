# Seed a runnable build without replacing mailbox settings from earlier builds.
if(NOT EXISTS "${TARGET_DIRECTORY}/config.ini")
  file(MAKE_DIRECTORY "${TARGET_DIRECTORY}")
  file(COPY_FILE "${SOURCE_CONFIG}" "${TARGET_DIRECTORY}/config.ini")
endif()
