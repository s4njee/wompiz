four_workspaces()
sh("set cube inside yes")
with record("cube-inside"):
    wait(0.4)
    spin(950, 300, 2.4, back=700)
    wait(1.8)
