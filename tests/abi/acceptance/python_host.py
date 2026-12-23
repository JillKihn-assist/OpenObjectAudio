# SPDX-License-Identifier: Apache-2.0
"""Load one libooa through one installed Python wrapper and print what it reports.

tools/abi_acceptance.py runs this with each SDK's wrapper on each library,
under `python -I`, so only the wrapper directory given here is importable.
"""

import json
import sys


def main() -> int:
    wrapper, library = sys.argv[1:3]
    sys.path.insert(0, wrapper)
    import ooa

    out = {"wrapper": getattr(ooa, "__file__", None), "features": list(getattr(ooa, "FEATURES", []))}
    try:
        lib = ooa.Library(library)
        # None marks a feature that the loaded library does not recognise.
        support = {name: lib.feature_support(name) for name in out["features"]}
    except Exception as error:  # noqa: BLE001 - the tool reports any refusal as a failed cell
        out["error"] = f"{type(error).__name__}: {error}"
        print(json.dumps(out))
        return 0
    out["abi"] = list(lib.abi)
    out["version"] = lib.version
    out["support"] = support
    print(json.dumps(out))
    return 0


if __name__ == "__main__":
    sys.exit(main())
