#!/bin/sh
# In place of bubblewrap where a test is about the reading and not the sandbox: drops the sandbox's
# arguments and runs the program.
while [ "$1" != "--" ]; do shift; done
shift
exec "$@"
