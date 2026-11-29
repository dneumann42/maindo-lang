## Modules and libraries

When compiling a file, Maindo reads the `.maindo` files in the same
directory as modules of the current library. A module's name comes from
its filename stem. An initial lowercase ASCII letter is capitalized. `export` selects
public definitions. Without an export list, all top-level definitions
and bindings are public. `include module` makes a sibling module's public
names available in the including module and re-exports them. An explicit
export list can select among local and included names.

Maindo automatically loads `maindo.Base`. Its exports, including
`if`, `echo`, and `range`, are available by name or through `maindo.Base`.
The bundled standard library is available with `require std`.

Each imported module's top-level statements run once per program. Functions
and commands can refer to later definitions. A top-level value must be
initialized before another expression reads it. A module used as a value
produces a record of its current exports. Calling a function through that
module record passes only the arguments given in the call.

Save these next two blocks in the same directory. In `numbers.maindo`,
define and export two functions.

<!-- example: {"fixture": "numbers.maindo"} -->
```maindo
export [double twice-plus-two]
fun double value { * value 2 }
fun twice-plus-two value { + (double value) 2 }
```

In `main.maindo`, use qualified names, unqualified imports, and aliases.
Run `bin/maindo --run path/to/main.maindo`.

<!-- example: {"files": ["numbers.maindo"]} -->
```maindo
use numbers
import numbers
import numbers as n
use numbers as math
use numbers import [twice-plus-two]

assert (= (numbers.double 21) 42)
assert (= (double 21) 42)
assert (= (n.double 21) 42)
assert (= (math.double 21) 42)
assert (= (twice-plus-two 20) 42)
assert (= (Numbers.double 21) 42)

module-value := eval "numbers"
assert (= (module-value.double 21) 42)
```

To share `numbers.maindo` across projects, install it as
`~/.local/maindo/tutorialTools/numbers.maindo`. In another project,
`require tutorialTools as tools` loads the library under the name
`tools`. Then `use tools.Numbers import [double]` makes `double` available
without qualification. A library can also be a single installed file named
`~/.local/maindo/tutorialTools.maindo`.

### Re-exporting a public interface

Put this facade in `public.maindo` alongside the earlier `numbers.maindo`.
`include` brings the names into scope, and `export` narrows the public
interface to the function downstream programs should call.

<!-- example: {"fixture": "public.maindo"} -->
```maindo
include numbers
export [twice-plus-two]
```

<!-- example: {"files": ["numbers.maindo", "public.maindo"]} -->
```maindo
import public
assert (= (twice-plus-two 20) 42)
assert (= (Public.twice-plus-two 20) 42)
```
