
- abide by _ (underscore) prefix for private member variables
- first letter of a private function should be lowercase, public functions should be uppercase
- use std::array instead of std::vector unless the max size of the variable is never known or possibly volatile
- functions that are experimental, possiblely broken, or will likely be removed later down the line are suffixed with EXT
- do not leave comments unless there is some very rare insight that must be written down because its extremely hard to trace (this means 99% of the time you want to write a comment; DONT)
- prefer readability over code compression, that being i would rather you encapsulate some logic in helper function with a clear name then put the logic directly inside the body
