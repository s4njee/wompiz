from PIL import Image
three()
settings(360, 18); wait(2.0); glide(1240, 700, 0.1); idle()
s = wz.screenshot()
Image.frombytes("RGB", (s.w, s.h), s.px).save(os.path.join(OUT, "settings.png"))
