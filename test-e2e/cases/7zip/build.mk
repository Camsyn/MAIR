include makefile.gcc

$(PROGPATH): private override CXX := cd $(O) && $(CXX)
$(PROGPATH): private PROGPATH := $(notdir $(PROGPATH))
$(PROGPATH): private OBJS := $(notdir $(OBJS))
