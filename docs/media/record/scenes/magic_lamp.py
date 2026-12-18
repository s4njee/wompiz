sh("effect magic_lamp on"); sh("set magic_lamp time 0.7")
three()
with record("magic-lamp"):
    wait(0.5)
    glide(1122, 132, 0.6); click(); wait(1.1)
    glide(684, 222, 0.4); click(); wait(1.2)
    sh("activate Photos"); wait(1.1)
    sh("activate Music"); wait(1.5)
