sh("effect water on")
three()
with record("water"):
    wait(0.5)
    for (x, y) in ((300, 520), (900, 300), (620, 380), (180, 200), (1080, 600)):
        glide(x, y, 0.35); click(); wait(0.45)
    wait(0.6)
    sh("rain on"); wait(3.2); sh("rain off"); wait(1.6)
