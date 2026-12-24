# Build the native engine.
all:
	$(MAKE) -C native

clean:
	$(MAKE) -C native clean

.PHONY: all clean
