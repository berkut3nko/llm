"""Minimal to-do list CLI. The list lives in the JSON file named by TODO_FILE (default: todo.json)."""
import argparse
import json
import os
import sys


def store_path():
    return os.environ.get("TODO_FILE", "todo.json")


def load():
    try:
        with open(store_path(), encoding="utf-8") as f:
            return json.load(f)
    except FileNotFoundError:
        return []


def save(items):
    with open(store_path(), "w", encoding="utf-8") as f:
        json.dump(items, f, indent=1)


def cmd_add(args):
    items = load()
    new_id = max((i["id"] for i in items), default=0) + 1
    items.append({"id": new_id, "text": args.text, "done": False})
    save(items)
    print(f"added {new_id}")


def cmd_list(args):
    for i in load():
        if args.pending and i["done"]:
            continue
        mark = "x" if i["done"] else " "
        print(f"[{mark}] {i['id']} {i['text']}")


def cmd_done(args):
    items = load()
    for i in items:
        if i["id"] == args.id:
            i["done"] = True
            save(items)
            print(f"done {args.id}")
            return 0
    print(f"no item {args.id}", file=sys.stderr)
    return 1


def main(argv=None):
    ap = argparse.ArgumentParser(prog="todo")
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("add", help="add an item")
    p.add_argument("text")
    p.set_defaults(fn=cmd_add)
    p = sub.add_parser("list", help="show the items")
    p.add_argument("--pending", action="store_true", help="only the items that are not done")
    p.set_defaults(fn=cmd_list)
    p = sub.add_parser("done", help="mark an item as done")
    p.add_argument("id", type=int)
    p.set_defaults(fn=cmd_done)
    args = ap.parse_args(argv)
    return args.fn(args) or 0


if __name__ == "__main__":
    sys.exit(main())
