# Vendored VOLK

`volk/` contains the GNU Radio VOLK `main` tree at
`a22b6deb6af4425156b8f882c53fa907cd4a8fe4`. Its source, license and
per-file notices are included. [Upstream repository](https://github.com/gnuradio/volk)

The pristine import is Mercury commit `4983ffc7`. The following commit
`772604c9` adds the fused flooding sum-product LDPC update, its phi0
lookup kernel, shared graph layout, and VOLK build-system declarations.
To extract the local changes as a patch against that upstream revision,
run this from the Mercury root:

```sh
git diff --relative=third_party/volk 4983ffc7 772604c9 -- third_party/volk
```

Mercury includes the two kernel headers directly and compiles one object
per instruction set. A normal modem build uses the vendored source with
no VOLK installation, code generation, or network access. The decoder tests
and comparison measurements are in [the LDPC findings](../docs/LDPC-FAST-FINDINGS.md).
