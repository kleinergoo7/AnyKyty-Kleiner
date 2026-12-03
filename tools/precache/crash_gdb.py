import re

import gdb

FATAL = {"SIGSEGV", "SIGBUS", "SIGILL", "SIGFPE", "SIGABRT"}
CREATION = re.compile(r"Libs::Graphics::.*(?:Create|Find)\w*Pipeline")


def quiet(command):
    try:
        gdb.execute(command, to_string=True)
    except gdb.error:
        pass


for setting in ("pagination off", "confirm off", "print thread-events off", "print inferior-events off",
                "debuginfod enabled off"):
    quiet("set " + setting)
quiet("handle all nostop noprint pass")
quiet("handle SIGINT nostop noprint pass")
quiet("handle SIGSEGV SIGBUS SIGILL SIGFPE SIGABRT stop print nopass")


def value(expression):
    try:
        return int(gdb.parse_and_eval(expression)) & 0xFFFFFFFFFFFFFFFF
    except (gdb.error, RuntimeError):
        return None


def stage_hashes():
    found = []
    for index, stage in enumerate(("vs", "hs", "ds", "ps")):
        for form in ("stages._M_elems[%d]", "stages[%d]"):
            pointer = value(form % index)
            if pointer is None:
                continue
            if pointer:
                shader = value(f"({form % index})->info.shader_hash")
                if shader is not None:
                    found.append((stage, shader))
            break
    return found


def crashing_shader():
    frame = gdb.newest_frame()
    depth = 0
    while frame is not None and depth < 96:
        name = frame.name() or ""
        if CREATION.search(name):
            frame.select()
            stages = stage_hashes()
            if stages:
                main = next((h for s, h in stages if s == "ps"), stages[0][1])
                return "graphics", main, name, ",".join(f"{s}:{h:016x}" for s, h in stages)
            shader = value("module.info.shader_hash")
            if shader is not None:
                return "compute" if "Compute" in name or "compute" in name else "module", shader, name, ""
        frame = frame.older()
        depth += 1
    return None


def finish(code):
    gdb.execute(f"quit {code}")


def exited():
    code = value("$_exitcode")
    if code is not None:
        finish(code)
    number = value("$_exitsignal")
    finish(128 + number if number is not None else 1)


last_stop = {}
gdb.events.stop.connect(lambda event: last_stop.update(signal=getattr(event, "stop_signal", None)))
gdb.execute("run")
while True:
    inferior = gdb.selected_inferior()
    if inferior.pid == 0 or not inferior.threads():
        exited()
    name = last_stop.pop("signal", None)
    if name in FATAL:
        thread = gdb.selected_thread()
        label = (thread.name or "") if thread is not None else ""
        shader = crashing_shader()
        if shader:
            kind, main, function, stages = shader
            print(f"[precook-crash] signal={name} kind={kind} hash={main:016x} thread={label or '?'} frame={function}"
                  + (f" stages={stages}" if stages else ""), flush=True)
        else:
            print(f"[precook-crash] signal={name} kind=unknown thread={label or '?'}", flush=True)
            quiet("frame 0")
        print(gdb.execute("bt 24", to_string=True), flush=True)
        quiet("kill")
        finish(139)
    gdb.execute("continue")
