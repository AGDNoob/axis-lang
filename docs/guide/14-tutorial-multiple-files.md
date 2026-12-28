# Tutorial: A Program With Several Files

> **New in v1.4.0.** You need this version for the tutorial, `axis --version` shows which one you have.

In this tutorial, a hero fights a dragon. The program starts as one file. Step by step it gets a second file, a folder, a second program that uses the same code, and at the end it becomes a standalone binary.

You should know [functions](04-functions.md) and [fields](06-fields.md). All rules about imports are in [Multiple Files](13-imports.md), here you only need to follow the steps.

## Step 1: One File

Make a new folder, and in it a file `main.axis`:

```axis
mode script

Fighter: field:
    name: str = ""
    health: i32 = 100
    strength: i32 = 10

func attack(attacker: Fighter, update target: Fighter):
    target.health = damaged(target.health, attacker.strength)

func damaged(health: i32, damage: i32) -> i32:
    when damage > health:
        return 0
    return health - damage

hero: Fighter = Fighter("Hero", 50, 12)
dragon: Fighter = Fighter("Dragon", 80, 7)

while hero.health > 0 and dragon.health > 0:
    attack(dragon, hero)
    attack(hero, dragon)

write("Hero: ")
writeln(hero.health)
write("Dragon: ")
writeln(dragon.health)
```

Run it:

```bash
axis main.axis
```

```text
Hero: 1
Dragon: 0
```

That was close. The program works, but everything is in one place: what a fighter is, how a fight works, and the story of this one fight. If you want to write a second story, you have to copy the rest.

## Step 2: Move the Fighters to Their Own File

Make a file `fighter.axis` next to `main.axis`, and move the field and both functions to it. Write `export` in front of everything that `main.axis` needs:

`fighter.axis`:

```axis
export Fighter: field:
    name: str = ""
    health: i32 = 100
    strength: i32 = 10

export func attack(attacker: Fighter, update target: Fighter):
    target.health = damaged(target.health, attacker.strength)

func damaged(health: i32, damage: i32) -> i32:
    when damage > health:
        return 0
    return health - damage
```

It has no `mode` line, because you never start this file. Only the file that you start needs one.

In `main.axis`, the `import` line takes the place of what you have moved:

`main.axis`:

```axis
mode script

import fighter.axis

hero: fighter.Fighter = fighter.Fighter("Hero", 50, 12)
dragon: fighter.Fighter = fighter.Fighter("Dragon", 80, 7)

while hero.health > 0 and dragon.health > 0:
    fighter.attack(dragon, hero)
    fighter.attack(hero, dragon)

write("Hero: ")
writeln(hero.health)
write("Dragon: ")
writeln(dragon.health)
```

Start it as before. You only name `main.axis`, the compiler finds the other file through the `import` line:

```bash
axis main.axis
```

```text
Hero: 1
Dragon: 0
```

The import line has the ending of the file, `fighter.axis`. In the code it is only `fighter`.

## Step 3: Some Things Stay Private

`damaged` has no `export`. It is a helper of `fighter.axis`, and nobody else has to know about it. Try to use it in `main.axis` anyway, with this line at the end:

```axis
writeln(fighter.damaged(10, 3))
```

```text
  File "main.axis", line 16
    writeln(fighter.damaged(10, 3))
            ^
  Error: 'damaged' is private in 'fighter.axis', write 'export' in front of it to use it here
```

You get the same message if you forget an `export`. Here it is what we want, so delete the line again.

Private names are never in the way: `main.axis` could have its own function `damaged`, and both would work.

## Step 4: Import Single Names

`fighter.Fighter` is a bit long. If you list the names that you need, you can use them without the file in front:

`main.axis`:

```axis
mode script

import Fighter, attack from fighter.axis

hero: Fighter = Fighter("Hero", 50, 12)
dragon: Fighter = Fighter("Dragon", 80, 7)

while hero.health > 0 and dragon.health > 0:
    attack(dragon, hero)
    attack(hero, dragon)

write("Hero: ")
writeln(hero.health)
write("Dragon: ")
writeln(dragon.health)
```

Now the code looks like in step 1, but the file is half as long.

Which way is better? With `fighter.attack`, everybody sees where the function comes from. With single names, the code is shorter. Use what is easier to read.

## Step 5: Use a Folder

The program should draw a bar for the health. That has nothing to do with fighting, so it gets its own file. Make a folder `ui`, and in it a file `bar.axis`:

```text
main.axis
fighter.axis
ui/
    bar.axis
```

`ui/bar.axis`:

```axis
import Fighter from ../fighter.axis

// One # for every 5 points of health
export func show(fighter: Fighter):
    write(fighter.name)
    write(" ")
    write(fighter.health)
    write(" ")
    points: i32 = 5
    while points <= fighter.health:
        write("#")
        points += 5
    writeln("")
```

An imported file can have imports too. The path starts at the folder of the file that it is written in. `bar.axis` is in `ui`, so it needs `..` to go up one folder.

`main.axis` is one folder higher, and goes down into `ui`:

`main.axis`:

```axis
mode script

import Fighter, attack from fighter.axis
import ui/bar.axis

hero: Fighter = Fighter("Hero", 50, 12)
dragon: Fighter = Fighter("Dragon", 80, 7)

while hero.health > 0 and dragon.health > 0:
    attack(dragon, hero)
    attack(hero, dragon)
    bar.show(hero)
    bar.show(dragon)
```

```text
Hero 43 ########
Dragon 68 #############
Hero 36 #######
Dragon 56 ###########
Hero 29 #####
Dragon 44 ########
Hero 22 ####
Dragon 32 ######
Hero 15 ###
Dragon 20 ####
Hero 8 #
Dragon 8 #
Hero 1
Dragon 0
```

The name in the code is only the last part of the path: `import ui/bar.axis` gives you `bar`.

Both `main.axis` and `bar.axis` import `Fighter`. The compiler still loads `fighter.axis` only once, so it is the same type in both files, and `main.axis` can pass its hero to `bar.show`.

## Step 6: A Second Program

Now it pays off. The hero should fight in an arena, against one enemy after the other. This is a new program, but the fight is the same.

The loop is still in `main.axis`. You cannot import it from there, because `main.axis` is a script with code outside of functions. So make it a function, and add it at the end of `fighter.axis`:

```axis
export func duel(update hero: Fighter, update enemy: Fighter):
    while hero.health > 0 and enemy.health > 0:
        attack(enemy, hero)
        attack(hero, enemy)
```

Then make a file `arena.axis` next to `main.axis`:

`arena.axis`:

```axis
mode script

import Fighter, duel from fighter.axis
import ui/bar.axis

hero: Fighter = Fighter("Hero", 50, 12)

enemy: Fighter = Fighter("Rat", 10, 1)
duel(hero, enemy)
bar.show(hero)

enemy = Fighter("Wolf", 30, 4)
duel(hero, enemy)
bar.show(hero)

enemy = Fighter("Troll", 60, 6)
duel(hero, enemy)
bar.show(hero)
```

```bash
axis arena.axis
```

```text
Hero 49 #########
Hero 37 #######
Hero 7 #
```

`enemy = Fighter("Wolf", 30, 4)` gives the variable a completely new value. Constructors in an assignment are also new in v1.4.0.

There are two programs now, and what they have in common exists only once. If you change `attack`, both of them change. Scripts notice this on their own: they are compiled again if one of their imported files has changed.

## Step 7: A Standalone Binary

Imports work the same in compile mode. Make a file `game.axis`, with a `main()` function this time:

`game.axis`:

```axis
mode compile

import Fighter, duel from fighter.axis
import ui/bar.axis as health

func main() -> i32:
    hero: Fighter = Fighter("Hero", 50, 12)
    dragon: Fighter = Fighter("Dragon", 80, 7)

    duel(hero, dragon)
    health.show(hero)
    health.show(dragon)
    return 0
```

`as health` gives the file another name, only in `game.axis`. This helps if two files have the same name, or if a name is already taken.

Build it, and start the result:

```bash
# Windows
axis game.axis -o game.exe
./game.exe

# Linux
axis game.axis -o game
./game
```

```text
Hero 1
Dragon 0
```

All three files are in this one binary. You can give it to somebody who does not have AXIS, and none of the `.axis` files are needed any more.

## Step 8: Check Everything

`axis check` looks at the file and at everything it imports, without running it:

```bash
axis check game.axis --all
```

```text
game.axis: OK
```

If there is a mistake in `fighter.axis`, the message shows that file and the line in it. With `--all`, you also get a warning for imports that you do not use.

The [VS Code extension](https://marketplace.visualstudio.com/items?itemName=axis-lang.axis-language) does the same while you type.

## What You Have Now

```text
main.axis            the fight with the dragon, a script
arena.axis           the arena, a script
game.axis            the fight with the dragon, a standalone binary
fighter.axis         what a fighter is, and how a fight works
ui/
    bar.axis         how a fighter looks on the screen
```

What you have used:

| You want to | Write |
| ----------- | ----- |
| Make something available to other files | `export` in front of `func`, a field or an enum |
| Use a whole file | `import fighter.axis`, then `fighter.attack(...)` |
| Use single names | `import Fighter, attack from fighter.axis` |
| Use a file in a folder | `import ui/bar.axis` |
| Use a file in the folder above | `import ../fighter.axis` |
| Give a file another name | `import ui/bar.axis as health` |

## Try It Yourself

- Give `Fighter` a new member `armor: i32 = 0` that makes every hit weaker. You only need to change `fighter.axis`, all three programs still work.
- Put an enum `Element` with `Fire`, `Water` and `Earth` in a file `element.axis`, export it, and use it in `fighter.axis`.
- Let the player type the name of the hero with `input()`, see [I/O](09-io.md).

---

*This is the last chapter of the AXIS Language Guide. Now you know the whole language, go and build something.*

← [Multiple Files](13-imports.md)
