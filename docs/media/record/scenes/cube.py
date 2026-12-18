four_workspaces()
with record("cube"):
    wait(0.8)
    chord(KEY["right"], "super"); wait(1.6)
    chord(KEY["right"], "super"); wait(1.6)
    glide(900, 380, 0.4)
    hold("ctrl", "alt"); press(); glide(560, 400, 1.0); glide(300, 380, 0.3); release(); let_go()
    wait(2.4)
    chord(KEY["1"], "super"); wait(2.2)
