"""Punto di ingresso: ``python3 -m telemetry_dashboard``."""

import sys

from .app import main

if __name__ == "__main__":
    sys.exit(main())
