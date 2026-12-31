// worker.h - the process that holds the model.
//
// The server starts "hephaestus --worker" as a child and talks to it over its
// stdin and stdout, one JSON object per line. A separate process means that
// unloading returns every byte of RAM and VRAM, and that a crash inside the
// engine or the graphics driver does not take the admin screen down.
//
// server -> worker
//   {"op":"load","engine":dir,"model":file,"cache_dir":dir,"ctx":16384,"memory":"light","vram_reserve_mib":1024,"draft_tokens":2,"threads":0}
//   {"op":"chat","id":1,"effort":"low","master":text|null,"messages":[{"role","content","reasoning_content"}],"max_tokens":4096,
//    "temperature":..,"top_p":..,"top_k":..,"min_p":..,"presence_penalty":..,"seed":..,"stop":[..]}   (absent: publisher's value)
//   {"op":"bench","id":2,"prompt_tokens":512,"gen_tokens":128,"runs":3}
//   {"op":"cancel","id":1}
//   closing stdin ends the worker
// server -> worker, for an image or video AI (worker_media.c). One worker holds one AI, so a worker gets either kind of "load"
//   {"op":"load","kind":"image"|"video","id":"owner/repo:pack","engine":dir,"model":folder of the pack,"memory":"light","vram_reserve_mib":1024,"threads":0}
//   {"op":"make","id":1,"prompt":text,"width":1024,"height":1024,"frames":0,"seed":123,     frames 0: a picture
//    "loras":[{"path":file,"strength":0.8}],"image":Base64 of the PNG or JPEG to edit}      both may be absent
// worker -> server
//   {"ev":"load","progress":0.4}   {"ev":"ready","info":{..}}   {"ev":"fatal","code","message"}
//   {"ev":"prompt","id","done","total"}   {"ev":"text","id","kind":"reasoning"|"content","text","n"}
//   {"ev":"done","id","finish":"stop"|"length"|"cancelled","stats":{..}}   {"ev":"error","id","code","message"}
//   {"ev":"count","id","n"} instead of text during a benchmark
//   {"ev":"bench","id","run","prompt_tok_s","gen_tok_s","first_token_ms"}, then "done"
//   {"ev":"step","id","stage":"read"|"draw"|"decode"|"pack","done","total"}      total 0: not known
//   {"ev":"file","id","type":"image/png"|"video/webm","width","height","frames","fps","b64"}, then "done" with "stats":
//   {"seed","read_ms","draw_ms","decode_ms","total_ms"}
#ifndef HP_WORKER_H
#define HP_WORKER_H

int hp_worker_main(void);

#endif
