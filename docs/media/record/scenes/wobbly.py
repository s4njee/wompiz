gtk("photos", "Photos", 520, 420, 700, 150)
term("Terminal", "code", 72, 20, 90, 80)
with record("wobbly"):
    wait(0.5); glide(340, 94, 0.5)
    drag([(560, 180), (720, 330), (470, 430), (300, 260), (380, 110)], 2.8)
    wait(1.4)
    chord(KEY["up"], "super"); wait(1.5)
    chord(KEY["up"], "super"); wait(1.6)
