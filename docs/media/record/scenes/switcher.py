sh("effect switcher on")
five()
with record("switcher"):
    wait(0.5)
    hold("alt"); tap(KEY["tab"]); wait(1.0)
    for _ in range(3):
        tap(KEY["tab"]); wait(0.8)
    let_go("alt"); wait(1.2)
    sh("set switcher mode flip")
    hold("alt"); tap(KEY["tab"]); wait(1.0)
    tap(KEY["tab"]); wait(0.8); tap(KEY["tab"]); wait(0.8)
    let_go("alt"); wait(1.2)
