"""Writes qwen4_prompts.json, the expected results of tests/test_prompt.c.

usage: make_qwen4_prompts.py Qwen4-35B-A3B.jinja
The template is the one llama.cpp ships in models/templates (needs: pip install jinja2).
"""
import json, os, sys
from jinja2 import nodes
from jinja2.ext import Extension
from jinja2.sandbox import ImmutableSandboxedEnvironment


class Generation(Extension):
    tags = {"generation"}

    def parse(self, parser):
        line = next(parser.stream).lineno
        body = parser.parse_statements(["name:endgeneration"], drop_needle=True)
        return nodes.CallBlock(self.call_method("_same"), [], [], body).set_lineno(line)

    def _same(self, caller):
        return caller()


env = ImmutableSandboxedEnvironment(trim_blocks=True, lstrip_blocks=True, extensions=[Generation, "jinja2.ext.loopcontrols"])
template = env.from_string(open(sys.argv[1], encoding="utf-8").read())
U, S, D = (lambda t: {"role": "user", "content": t}), (lambda t: {"role": "system", "content": t}), (lambda t: {"role": "developer", "content": t})


def A(text, thought=None):
    m = {"role": "assistant", "content": text}
    if thought is not None:
        m["reasoning_content"] = thought
    return m


conversations = [
    ("", [U("Hello")]),
    ("You are the assistant of a bakery.\n\n- Be brief.\n", [U("Hello")]),
    ("", [S("Answer in German."), U("Hello")]),
    ("Master", [D("Developer text"), U("  spaces stay  "), A("Hi!", "The user greets me."), U("Bye")]),
    ("", [U("a"), A("b"), U("c"), A("", "only a thought"), U("d")]),
    ("Grüße 🥖 日本語", [U("Ünïcödé 🎉\r\n\ttab"), A("```c\nint x;\n```", "code"), U("")]),
]
cases = []
for effort in ("off", "low", "high", "xhigh"):
    for master, messages in conversations:
        full = ([S(master)] if master else []) + messages
        cases.append({
            "effort": effort, "master": master, "messages": messages,
            "expect": template.render(messages=full, reasoning_effort=effort, add_generation_prompt=True),
        })
out = os.path.join(os.path.dirname(os.path.abspath(__file__)), "qwen4_prompts.json")
with open(out, "w", encoding="utf-8", newline="\n") as f:
    json.dump(cases, f, ensure_ascii=False, indent=1)
print(len(cases), "cases")
