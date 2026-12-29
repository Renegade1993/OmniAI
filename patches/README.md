# Five mends for OmniAI

Base commit: `ba8d27d`. The patches fit that commit only, not the public release 0.2.4.

They carry no surrounding lines, so git places them by line number. Apply them in order, on an unchanged base, and do each written step before the next patch.

## How to apply

For each patch: `git apply --unidiff-zero <patch>`

1. `0001-Allies-are-no-enemies.patch`, then by hand:
   - **1a.** `CMakeLists.txt`, target `omniai_tests`: the test program now links the engine. Below `eval/CombatEvaluator.cpp`, add any other `eval` source that the plugin itself builds and the linker reports as missing.
   - **1b.** `OmniAI.cpp`, `OmniAI::assessThreats`: in the test that picks the enemy heroes, replace the part that asks for a valid owner other than us with `omniai::v2::isFoe(*cb, playerID, h->tempOwner)`. Keep the other conditions.
2. `0002-Forget-old-paths-when-the-game-says-so.patch`
3. `0003-Take-the-troops-a-garrison-window-offers.patch`
4. `0004-Wait-until-a-move-or-a-fight-has-settled.patch`, then by hand:
   - **4a.** `OmniAI.cpp`, `OmniAI::move`: just before the part about jumps in the steps stands a wait of up to 20 seconds for open questions, battles and movements. Remove all of it, with the part of its comment that describes the wait, and put this in its place:

     ```cpp
     	const ObjectInstanceID heroId = hero->id;
     	settle();
     	hero = cb->getHero(heroId);
     	if(!hero)
     		return false;   // lost in the fight waited for
     ```
5. `0005-Buy-the-main-hero-a-spellbook.patch`

## What was tested

- The set was applied in this order, with the written steps, to a clean copy of the base. The result builds, and all 155 unit checks pass (122 before).
- Each mend has checks that fail without it.
- The checks play the real code on a small made-up game with a made-up server (`tests/FakeGame.h`).

No real game was played with these mends. How the real server answers, and whether the player gets stronger, is not known.
