# Alcubierre audit patch: delegated runtime checks

Build the patched engine on Windows and keep a known-good unpatched executable available as a baseline. Do not copy either binary over the other. Run the stock pass on identical retail assets on both OpenGL and Vulkan; the frame gate now requires repeatable baselines and rejects material visual drift.

Run these gameplay and editor cases on the patched binary:

- **Intercept:** Hold a cruiser’s brace. Approach in a small attacker at steady 60 FPS and with an artificially long frame. A strong brace must intercept even when the attacker would pass through the entire inner buffer in one frame. A genuinely weak or off brace must not intercept. Repeat with first contact in the final movement interval. The attacker stops at contact, controls recover after a player departure, and the intercept cue plays once.
- **Simultaneous arrivals:** Put a ship just out of arrival in the path of another transit. During its visual tail, it is back under ordinary gameplay rules and can use its own brace normally.
- **Docking and tide:** In a cargo dock or support rearm mission, let the target start warp during final approach. No attachment, log or repair should occur while the target is carried. After interruption, it can resume. Try Lua and SEXP docking against a carried ship; the denied action must leave the pose unchanged. Repeat a tide pass with a braced and then unbraced assembly and confirm its docked geometry stays intact.
- **Class swaps:** From a non-override warp callback, swap ordinary and Alcubierre classes during arrival and departure. Check player control, NPC retry, and that a follower does not finish the leader’s arrival. Separately change a defender from fighter to capital during a live tide crossing.
- **Renderers:** On Vulkan, enable synchronization validation and put two lenses partially on top of each other while moving the view. No read/write validation errors or stale snapshot should appear. Check an ordinary stock distortion and both supported/fallback lens rendering paths.
- **Editors and multiplayer:** In classic FRED and QtFRED, round-trip a native warp and a custom fireball named `FSO::Alcubierre` in one mission. In a host/client session, confirm native warp falls back to a conventional visual and buffers stay disabled. Test a hook that repairs a subsystem before its destruction is committed, and then a normal committed host destruction; confirm log, HP, and client state agree.

The isolated geometry, worker pool, stock comparison, and runner tests can run without content or a full game build. They do not replace these runtime checks.
