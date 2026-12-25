# models/face/arkit/<id>.json → makeup_looks.h: the built-in looks, inside the
# engine on every platform. Run as: cmake -DDIR=… -DOUT=… -P this.
file(GLOB _files ${DIR}/*.json)
list(SORT _files)
set(_text "// Generated from models/face/arkit — do not edit.\n#pragma once\n")
string(APPEND _text "struct BuiltinLook { const char *id, *json; };\nstatic const BuiltinLook kBuiltinLooks[] = {\n")
foreach(_f ${_files})
    get_filename_component(_id ${_f} NAME_WE)
    file(READ ${_f} _src)
    string(APPEND _text "{\"${_id}\", R\"LOOK(${_src})LOOK\"},\n")
endforeach()
file(WRITE ${OUT} "${_text}};\n")
