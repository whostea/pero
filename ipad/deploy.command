#!/bin/bash
cd "$(dirname "$0")"; ./sign.sh > deploy.out 2>&1; echo "exit $?" >> deploy.out
exit
