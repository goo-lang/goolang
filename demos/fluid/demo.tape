# demo.tape: makes the recording of README.md with vhs 2.0.1. Run it from the
# root of the repository, after `make lexer`. ffmpeg then makes the file about
# five times smaller, with fewer frames and colours:
#
#     vhs demos/fluid/demo.tape
#     ffmpeg -i fluid-large.gif -vf 'fps=10,split[a][b];[a]palettegen=max_colors=48[p];[b][p]paletteuse=dither=none:diff_mode=rectangle' demos/fluid/demo.gif
#
# It records a real run.
Output fluid-large.gif

Set Shell bash
Set Columns 82
Set Rows 25
Set FontSize 12
Set Padding 8
Set Framerate 15
Set TypingSpeed 25ms
Set CursorBlink false

Hide
Type "export PS1='$ ' GOOROOT=$PWD && clear"
Enter
Sleep 500ms
Show

Type "bin/goo run -O2 demos/fluid/fluid.go -- -frames 400"
Sleep 500ms
Enter
Sleep 14500ms
