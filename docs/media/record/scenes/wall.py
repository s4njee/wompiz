sh("effect cube off"); sh("effect wall on")
four_workspaces()
with record("wall"):
    wait(0.6)
    for _ in range(3):
        chord(KEY["right"], "super"); wait(1.1)
    chord(KEY["1"], "super"); wait(1.5)
