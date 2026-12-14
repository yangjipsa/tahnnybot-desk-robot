# The smile model is optional and not part of this repository (it was trained on FER2013, which has no open licence).
# Put your own 48x48 int8 smile/neutral model at main/smile48.tflite to turn the smile reaction on.
set(_embed "font_kr.bin" "tahnny.tflite")
if(EXISTS ${CMAKE_CURRENT_LIST_DIR}/smile48.tflite)
    list(APPEND _embed "smile48.tflite")
    set(_have_smile 1)
endif()
idf_component_register(SRCS "main.cpp" "eye.cpp" "net.cpp" "llm.cpp" "voice.cpp" "wakeword.cpp" "servo.cpp" "expression.cpp" "audio.cpp" INCLUDE_DIRS "." EMBED_FILES ${_embed} LDFRAGMENTS "extram.lf")
if(_have_smile)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE HAVE_SMILE_MODEL=1)
endif()

# ESP-SR registers an esp-dl op list; esp-dl then compiles only listed ops and drops ones the face
# models need (PRelu). Register a list of every op/kernel so esp-dl builds everything again.
idf_build_get_property(build_components BUILD_COMPONENTS)
if("espressif__esp-dl" IN_LIST build_components)
    idf_component_get_property(_espdl_dir espressif__esp-dl COMPONENT_DIR)
    include(${_espdl_dir}/cmake/compile_register.cmake)
    idf_build_get_property(_python PYTHON)
    set(_all_ops ${CMAKE_BINARY_DIR}/espdl_all_ops.compile_req.yml)
    execute_process(COMMAND ${_python} ${CMAKE_CURRENT_LIST_DIR}/../tools/espdl_all_ops.py ${_espdl_dir}/spec ${_all_ops}
                            ${CMAKE_CURRENT_LIST_DIR}/../tools/espdl_ops_used.txt
                    RESULT_VARIABLE _rv)
    if(NOT _rv EQUAL 0)
        message(FATAL_ERROR "tools/espdl_all_ops.py failed")
    endif()
    esp_dl_compile_add_yml(${_all_ops})
endif()
