# deko3d

[deko3d](https://github.com/devkitPro/deko3d) 0.5.0 with bug fixes, from the deko3d branch of mesa-nx:

- Clearing a command buffer lost all but its last chunk of control memory, with each frame of LSFG for example.
- The first level of an image of 6 to 8 rows was described with another tile size than it is laid out with.
- The alpha of the destination was blended with the factor of the colors.
- Copies ignored the first layer of the source, and flips its position.
- Binding vertex buffers wrote past the command memory that it reserved.

`generated` has what its Makefile writes with dekotools from the `.def` and `.mme` files.
