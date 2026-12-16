# Charmbracelet VHS tape for SantientPHP Native GUI Compilation
Output assets/demos/native_gui_window.gif
Set Shell "bash"
Set FontSize 16
Set Width 960
Set Height 540
Set Theme "GitHub Dark"
Set TypingSpeed 45ms

Type "sphc build examples/gui_window.sph -O2 --gui -o build/gui_window"
Enter
Sleep 1.5s

Type "ls -lh build/gui_window*"
Enter
Sleep 1s

Type "./build/gui_window &"
Enter
Sleep 2.5s

