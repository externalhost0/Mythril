
### naming
- abide by _ (underscore) prefix for private member variables
- first letter of a private function should be lowercase, public functions should be uppercase
- functions that are experimental, possiblely broken, or will likely be removed later down the line are suffixed with EXT

### code-style
- use std::array instead of std::vector unless the max size of the variable is never known or possibly volatile
- prefer readability over code compression, that being i would rather you encapsulate some logic in helper function with a clear name then put the logic directly inside the body
- do not leave comments unless there is some very rare insight that must be written down because its extremely hard to trace (this means 99% of the time you want to write a comment; DONT)

### debugging
- always attempt to provide logging in the form of `ASSERT` (for terminating behavior) or `LOG` (for non terminating behavior) macros
  - `LOG_SYSTEM` should be used in basically all cases
- when using the KosmicKrisp driver for macOS and non trivial bugs are found, be aware of these workarounds: https://docs.mesa3d.org/drivers/kosmickrisp/workarounds.html#workarounds
