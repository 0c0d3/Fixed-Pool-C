#!/usr/bin/env bash
# Compatibility wrapper: the DGB cutover now lives in final_prod_cutover.sh.
#   sudo bash tests/final_prod_dgb.sh   ==   sudo bash tests/final_prod_cutover.sh --coin DGB
exec bash "$(cd "$(dirname "$0")" && pwd)/final_prod_cutover.sh" --coin DGB "$@"
