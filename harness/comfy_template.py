"""Turn a ComfyUI UI-format workflow (e.g. a built-in template) into an API-format job.

  graph = convert(template_json, object_info, set_values={node_id: {input: value}}, switches={switch_node_id: bool})

- Widget values are mapped onto the node's widget inputs in definition order (linked widgets skip their value,
  seed-like inputs eat the extra "control_after_generate" value).
- Subgraphs are flattened (their nodes get ids "<outer>:<inner>").
- ComfySwitchNode / PrimitiveBoolean switches are resolved statically, so the unused branch (and the model files it
  would need) is never validated.
- Frontend-only nodes (notes) and preview nodes are dropped; only nodes reachable from real output nodes stay.
"""
import json

FRONTEND_ONLY = {"Note", "MarkdownNote", "Reroute", "PrimitiveNode"}
PREVIEW = {"PreviewImage", "MaskPreview", "Preview3DAdvanced", "Preview3D", "PreviewAudio", "PreviewAny"}


def _sub_widgets(spec: list, key) -> list[tuple[str, bool]]:
    """Widget inputs that a dynamic combo (COMFY_DYNAMICCOMBO_V3) adds for the chosen option."""
    opts = spec[1] if len(spec) > 1 and isinstance(spec[1], dict) else {}
    for o in opts.get("options", []):
        if o.get("key") == key:
            return _widget_inputs({"input": o.get("inputs", {})})
    return []


def _widget_inputs(info: dict) -> list[tuple[str, bool]]:
    """(name, has_control_after_generate) for every widget-type input, in definition order."""
    out = []
    for section in ("required", "optional"):
        for name, spec in (info.get("input", {}).get(section) or {}).items():
            t = spec[0]
            opts = spec[1] if len(spec) > 1 and isinstance(spec[1], dict) else {}
            # COMFY_MATCHTYPE_* are typed sockets (switch branches), not widgets; LOAD_3D is the 3D viewport widget.
            simple = {"INT", "FLOAT", "STRING", "BOOLEAN", "COMBO", "COLOR", "LOAD_3D"}
            # Multi-type sockets such as "FLOAT,INT" are widgets too.
            is_widget = isinstance(t, list) or t in simple or (isinstance(t, str) and "," in t and
                                                               any(x.strip() in simple for x in t.split(","))) \
                or (str(t).startswith("COMFY_") and not str(t).startswith("COMFY_MATCHTYPE")) \
                or opts.get("forceInput") is False
            if opts.get("forceInput"):
                is_widget = False
            if is_widget:
                out.append((name, bool(opts.get("control_after_generate"))))
    return out


def _flatten(wf: dict):
    """Returns (nodes, links) with subgraph instances expanded. links: id -> (src_node, src_slot, dst_node, dst_slot)."""
    nodes, links = {}, {}
    subgraphs = {sg["id"]: sg for sg in (wf.get("definitions", {}) or {}).get("subgraphs", [])}

    def add(nlist, llist, prefix):
        for l in llist:
            if isinstance(l, dict):
                lid, a, s, b, d = l["id"], l["origin_id"], l["origin_slot"], l["target_id"], l["target_slot"]
            else:
                lid, a, s, b, d = l[0], l[1], l[2], l[3], l[4]
            links[f"{prefix}{lid}"] = (f"{prefix}{a}", s, f"{prefix}{b}", d)
        for n in nlist:
            nid = f"{prefix}{n['id']}"
            if n["type"] in subgraphs:
                sg = subgraphs[n["type"]]
                inner = f"{nid}:"
                add(sg["nodes"], sg.get("links", []), inner)
                # wire subgraph inputs/outputs: inner virtual nodes -10 (inputs) and -20 (outputs)
                nodes[nid] = {"_subgraph": sg, "_inner": inner, **n}
            else:
                nodes[nid] = dict(n, _id=nid, _prefix=prefix)
    add(wf["nodes"], wf.get("links", []), "")
    return nodes, links, subgraphs


def convert(wf: dict, object_info: dict, set_values: dict | None = None, switches: dict | None = None) -> dict:
    set_values = {str(k): v for k, v in (set_values or {}).items()}
    nodes, links, subgraphs = _flatten(wf)
    by_link_dst = {}  # (dst_node, dst_slot) -> (src_node, src_slot)
    for lid, (a, s, b, d) in links.items():
        by_link_dst[(b, d)] = (a, s)

    # Resolve subgraph boundaries: an input slot of a subgraph instance feeds inner links from node -10 slot k;
    # an inner link into -20 slot k is output k of the instance.
    def resolve_src(src_node: str, src_slot: int):
        n = nodes.get(src_node)
        if n is not None and n.get("type") in PREVIEW:
            # Preview nodes pass their input through as an output in current ComfyUI; templates chain through them.
            src = by_link_dst.get((src_node, 0))
            return resolve_src(*src) if src else None
        if n is not None and "_subgraph" in n:  # output of a subgraph instance
            inner = n["_inner"]
            for (b, d), (a, s) in by_link_dst.items():
                if b == f"{inner}-20" and d == src_slot:
                    return resolve_src(a, s)
            return None
        if src_node.endswith(":-10"):  # subgraph input
            outer = src_node[: -len(":-10")]
            inst = nodes[outer]
            name = inst["_subgraph"]["inputs"][src_slot]["name"] if inst["_subgraph"].get("inputs") else None
            for i, inp in enumerate(inst.get("inputs", [])):
                if inp.get("name") == name and inp.get("link") is not None:
                    src = by_link_dst.get((outer, i))
                    return resolve_src(*src) if src else None
            return None
        return (src_node, src_slot)

    api = {}
    for nid, n in nodes.items():
        if "_subgraph" in n or n["type"] in FRONTEND_ONLY or n["type"] in PREVIEW or n.get("mode", 0) in (2, 4):
            continue
        info = object_info.get(n["type"])
        if not info:
            continue
        inputs = {}
        linked = {}
        for slot, inp in enumerate(n.get("inputs", [])):
            if inp.get("link") is None:
                continue
            src = by_link_dst.get((nid, slot))
            src = resolve_src(*src) if src else None
            if src:
                linked[inp["name"]] = [src[0], src[1]]
        vals = list(n.get("widgets_values") or []) if isinstance(n.get("widgets_values"), list) else []
        specs = {**(info.get("input", {}).get("required") or {}), **(info.get("input", {}).get("optional") or {})}
        vi = 0
        for name, ctrl in _widget_inputs(info):
            if vi < len(vals):
                value = vals[vi]
                if name not in linked:
                    inputs[name] = value
                vi += 1
                if ctrl and vi < len(vals) and vals[vi] in ("fixed", "randomize", "increment", "decrement"):
                    vi += 1
                if specs.get(name, [None])[0] == "COMFY_DYNAMICCOMBO_V3":
                    # The chosen option's own widgets follow; the API names them "<combo>.<sub>".
                    for sub, _ in _sub_widgets(specs[name], value):
                        if vi < len(vals):
                            inputs[f"{name}.{sub}"] = vals[vi]
                            vi += 1
        inputs.update(linked)
        inputs.update(set_values.get(nid, {}))
        api[nid] = {"class_type": n["type"], "inputs": inputs}

    # Static switches: replace references to a switch's output with the chosen branch.
    switches = {str(k): v for k, v in (switches or {}).items()}

    def switch_value(nid):
        if nid in switches:
            return bool(switches[nid])
        sw = api[nid]["inputs"].get("switch")
        if isinstance(sw, list):  # driven by a PrimitiveBoolean
            src = api.get(sw[0], {})
            return bool(switches.get(sw[0], src.get("inputs", {}).get("value", False)))
        return bool(sw)

    changed = True
    while changed:
        changed = False
        for nid, node in list(api.items()):
            for k, v in node["inputs"].items():
                if isinstance(v, list) and v[0] in api and api[v[0]]["class_type"] == "ComfySwitchNode":
                    sw = v[0]
                    chosen = api[sw]["inputs"].get("on_true" if switch_value(sw) else "on_false")
                    node["inputs"][k] = chosen
                    changed = True

    # Keep only what real outputs need.
    outputs = [nid for nid, nd in api.items() if object_info[nd["class_type"]].get("output_node")]
    keep, stack = set(), list(outputs)
    while stack:
        nid = stack.pop()
        if nid in keep or nid not in api:
            continue
        keep.add(nid)
        for v in api[nid]["inputs"].values():
            if isinstance(v, list) and len(v) == 2 and isinstance(v[0], str):
                stack.append(v[0])
    return {nid: api[nid] for nid in keep}


def load(path: str) -> dict:
    with open(path, encoding="utf-8") as f:
        return json.load(f)
