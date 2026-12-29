# Workshop page text

## Title

Cops and Robbers Proto

## Summary (one line)

One robber, everybody else a cop. Steal, rob, stay unseen – the server tells on you.

## Description

```
COPS AND ROBBERS

A modern take on the classic Operation Flashpoint multiplayer mode:
one player is the robber, everyone else is the police.

THE IDEA
The robber lives off the island – stealing cars, robbing places, getting away.
Every crime is reported to the whole server: what happened and who did it.
The police start with basic gear. The longer the robber stays free, the harder
the case gets: more vehicles, better weapons, eventually the heavy stuff.

No career, no shop, no grinding. One round, one robber, everyone hunting.

STATUS (v0.3 – prototype)
- role bookkeeping: first player to spawn is the robber, everyone else is police
- server-to-all dispatch messages in chat
- crime detection: vehicle theft (the server reports every vehicle the robber
  climbs into) and murder (robber kills an AI)
- heat counter with police upgrade tiers (10 / 25 / 50)
Still missing: spawn points, loadouts, robbery/bank, own scenario, jail and
round reset. The Workshop item is updated in place, so subscribe once.

REQUIREMENTS
- Arma Reforger (PC), no extra mods, no addons, vanilla content
- Works on any scenario whose game mode derives from SCR_BaseGameMode

SERVER HOSTS
Roles and reports are server-authoritative. Clients need the mod subscribed;
the dedicated server downloads it via game.mods like any other addon.

FEEDBACK
Bug reports, balance ideas and "that's not how the old one worked" comments are welcome.
```
