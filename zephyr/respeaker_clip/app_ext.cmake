# Seeed Studio reSpeaker Clip 向けボード拡張ソースの組み込み
if(CONFIG_MG_RESPEAKER_CLIP)
  target_sources(app PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}/clip_audio.c
    ${CMAKE_CURRENT_LIST_DIR}/clip_board_hooks.c
    ${CMAKE_CURRENT_LIST_DIR}/clip_side_chat.c
  )
endif()
