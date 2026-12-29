# Fields

> To run the examples, put `mode script` in the first line of your file, see [Getting Started](01-getting-started.md#running-the-examples).

Fields are custom data types that group related values. They're similar to structs in C, but without methods.

## Defining a Field

```axis
Vec2: field:
    x: i32 = 0
    y: i32 = 0
```

## Using Fields

```axis
pos: Vec2
pos.x = 100
pos.y = 200
writeln(pos.x)    # 100
```

Fields are zero-initialized by default (using the default values from the definition).

> **New in v1.4.0:** a default value can also call a function: `id: i32 = next_id()`.

## Nested Fields

Fields can contain other fields:

```axis
Vec2: field:
    x: i32 = 0
    y: i32 = 0

Player: field:
    name: str = ""
    position: Vec2

p: Player
p.name = "Alice"
p.position.x = 50
p.position.y = 100
```

![Nested field layout — Player containing Vec2](img/field-layout.svg)

## Inline Anonymous Fields

You can define fields inline without creating a separate type:

```axis
Game: field:
    home: field:
        name: str = ""
        score: i32 = 0
    away: field:
        name: str = ""
        score: i32 = 0

g: Game
g.home.name = "Team A"
g.home.score = 3
g.away.name = "Team B"
g.away.score = 1
```

## Arrays of Fields

With the `Player` from above:

```axis
players: (Player; 5)
players[0].name = "Bob"
players[0].position.x = 10
players[1].name = "Charlie"
```

Inline fields in arrays:

```axis
team: field:
    members: (field; 11): [
        name: str = ""
        number: i32 = 0
    ]

t: team
t.members[0].name = "Alice"
t.members[0].number = 10
```

## Fields with `update`

Pass fields to functions with `update` to modify them:

```axis
func move(update pos: Vec2, dx: i32, dy: i32):
    pos.x = pos.x + dx
    pos.y = pos.y + dy

myPos: Vec2
move(myPos, 10, 20)
writeln(myPos.x)    # 10
writeln(myPos.y)    # 20
```

Without `update`, the parameter is read-only and the compiler reports an error.

## Constructors

The name of a field, called like a function, creates a value. The values fill the members in order, the other members get their default:

```axis
start: Vec2 = Vec2(10, 20)
start = Vec2(30)
writeln(start.x)    # 30
writeln(start.y)    # 0
```

It works wherever a value of this field is allowed, such as in an assignment, as an argument or inside another constructor.

> **New in v1.4.0:** constructors work in every expression. Before, they were only allowed in declarations, as arguments and inside other constructors.

## Copying Fields

Assigning a field copies all of its members, with or without `copy` in front:

```axis
original: Vec2
original.x = 100
original.y = 200

duplicate: Vec2 = copy original
duplicate.x = 999
writeln(original.x)    # still 100
```

## Constant Members

A `const` member gets its value from the default, the constructor or a copy, and cannot be changed afterwards:

```axis
Item: field:
    const id: i32 = 0
    count: i32 = 0

item: Item = Item(7, 1)
item.count = 2
item.id = 8        # ERROR
```

`const` in front of the type makes all members constant: `const Item: field:`.

## Fields in Other Files

> **New in v1.4.0**

With `export` in front, a field can be used in other files: `export Vec2: field:`. See [Multiple Files](13-imports.md).

## Why No Methods?

AXIS is value-oriented, not object-oriented. Data and functions are separate. Instead of `player.move(10, 20)`, you write `move(player, 10, 20)`. The function says with `update` if it changes its argument. This keeps the language simple.

## Next

[Enums and Match](07-enums-and-match.md)
