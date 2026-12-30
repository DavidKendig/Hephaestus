# Writes ui_files.c: the admin screen as byte arrays, so that the program is a single file.
# cmake -DOUT=ui_files.c -DUI=<folder> -P embed.cmake
set(files index.html app.css app.js icon.svg)
set(types "text/html@ charset=utf-8" "text/css@ charset=utf-8" "text/javascript@ charset=utf-8" "image/svg+xml")
set(arrays "")
set(table "")
foreach(i RANGE 3)
  list(GET files ${i} name)
  list(GET types ${i} type)
  string(REPLACE "@" "\;" type "${type}")   # a plain semicolon would split the list
  file(READ "${UI}/${name}" hex HEX)
  string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," bytes "${hex}")
  string(REGEX REPLACE "(................................................................................)" "\\1\n" bytes "${bytes}")
  string(APPEND arrays "static const unsigned char f${i}[] = {\n${bytes}\n};\n")
  string(APPEND table "    {\"/${name}\", \"${type}\", f${i}, sizeof f${i}},\n")
endforeach()
string(REPLACE "\\;" ";" table "${table}")
file(WRITE "${OUT}" "#include \"app.h\"\n\n${arrays}\nconst hp_ui_file hp_ui_files[] = {\n${table}    {0},\n};\n")
