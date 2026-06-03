CC      = gcc
CFLAGS  = -Wall -Wextra -std=gnu11 -O2

TARGET  = inotify_monitor

all: $(TARGET)

$(TARGET): inotify_monitor.c
	$(CC) $(CFLAGS) -o $(TARGET) inotify_monitor.c

clean:
	rm -f $(TARGET)

test: $(TARGET)
	@echo "--- Starting Integration Test ---"
	mkdir -p /tmp/test_watch
	
	# Chain commands to ensure they run in the SAME subshell
	# Capture the PID ($$!) to kill it cleanly at the end
	./$(TARGET) /tmp/test_watch & PID=$$! ; \
	sleep 1 ; \
	touch /tmp/test_watch/test.txt ; \
	echo "hello" > /tmp/test_watch/test.txt ; \
	rm /tmp/test_watch/test.txt ; \
	sleep 1 ; \
	kill $$PID
	
	@echo "--- Test Complete ---"

.PHONY: all clean test
