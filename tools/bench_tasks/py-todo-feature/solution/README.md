# todo

A tiny to-do list for the terminal. Items are stored in `todo.json`, or in the file named by `TODO_FILE`.

## Usage

```
python todo.py add "buy milk"     # prints: added 1
python todo.py list               # prints: [ ] 1 buy milk
python todo.py done 1             # prints: done 1
python todo.py list --pending     # only the items that are not done
```
