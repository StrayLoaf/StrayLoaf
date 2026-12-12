# 覆盖上游 sound/soc/qcom/Makefile：上游会把 apq8016、sc7180 等整批声卡一起编，
# 本包只需要 8250 平台声卡与 qdsp6 一组。qdsp6 子目录照用上游 Makefile，
# 它的对象清单按 auto.conf 里的 CONFIG 取值展开。
obj-m += snd-soc-sm8250.o
snd-soc-sm8250-y := sm8250.o
obj-m += qdsp6/
