.PHONY: all inner group1 group2 group3 group4 $(addprefix job,$(shell seq 1 36))
all: group1 group2 group3 group4
group1 group2 group3 group4:
	+@$(MAKE) --no-print-directory -f /child-wakeup.mk inner
inner: $(addprefix job,$(shell seq 1 36))
$(addprefix job,$(shell seq 1 36)):
	@/bin/sleep 0.1
