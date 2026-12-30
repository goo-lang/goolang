# demo.tape: makes demos/grid/demo.gif with vhs 2.0.1. Run it from the root of
# the repository, after `make lexer`:
#
#     vhs demos/grid/demo.tape
#
# It records real runs of a copy of the demo, so your source does not change.
Output demos/grid/demo.gif

Set Shell bash
Set Columns 104
Set Rows 31
Set FontSize 16
Set Padding 16
Set Framerate 20
Set TypingSpeed 25ms
Set CursorBlink false

Hide
Type "T=$(mktemp -d /var/tmp/grid-tape.XXXXXX) && mkdir $T/demos && cp -r demos/grid $T/demos/ && ln -s $PWD/bin $PWD/lib $PWD/goostd $T/ && cd $T && export GOOROOT=$T PS1='$ ' && clear"
Enter
Sleep 1s
Show

Type "# Five workers draw one picture over TCP. One of them gets kill -9."
Enter
Type "demos/grid/run_live.sh"
Sleep 500ms
Enter
Wait+Screen@60s /got kill -9 after/
Sleep 3s

Type "clear"
Enter
Type "# The picture is complete. Now 100 simulated runs with late messages:"
Enter
Type "bin/goo test --sim --seeds=100 --fault=late demos/grid/grid"
Sleep 500ms
Enter
Wait+Screen@60s /100 seeds: /
Sleep 4s

Type "# Two runs lost a tile. The seed of a run replays it, each time:"
Enter
Type "bin/goo test --sim --seeds=1 --first-seed=72 --fault=late demos/grid/grid"
Sleep 500ms
Enter
Wait+Screen@60s /1 seeds: /
Sleep 4s

Type "clear"
Enter
Type "# The coordinator counts a late result two times. Repair one line:"
Enter
Type "grep -n 'THE BUG' demos/grid/grid/coordinator.goo"
Enter
Sleep 2s
Type "sed -i 's/left-- .*THE BUG.*/if state[tile] != done { left-- }/' demos/grid/grid/coordinator.goo"
Enter
Sleep 1s
Type "bin/goo test --sim --seeds=100 --fault=late demos/grid/grid"
Sleep 500ms
Enter
Wait+Screen@60s /100 seeds: /
Sleep 4s

Hide
Type "cd - && rm -r $T"
Enter
Sleep 1s
