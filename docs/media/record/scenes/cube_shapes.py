four_workspaces()
sh("set cube shape cylinder"); sh("set cube zoom 0.9")
with record("cube-shapes"):
    wait(0.4)
    spin(900, 350, 1.8, back=760)
    wait(1.4)
    sh("set cube shape sphere")
    spin(900, 350, 1.8, back=760)
    wait(1.6)
