three()
with record("zoom"):
    wait(0.5)
    glide(900, 220, 0.5)
    for z in (1.4, 1.9, 2.5):
        sh(f"zoom {z}"); wait(0.35)
    glide(1100, 380, 1.0); glide(780, 300, 1.0); glide(300, 160, 1.2)
    sh("zoom 1"); wait(1.4)
