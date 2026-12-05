# Integral feedback controls on 472.12 and 516.94

The known Windows policy CONTROL interfaces on both versions expose the ordinary policy request. The six bytes that supply the integral sample counts and lower/upper Q12 defaults flow through policy construction and INFO. Static analysis found no corresponding request or independent active-ratio readback in the traced CONTROL methods for policy classes 0 and 3.

| Windows kernel | SHA-256 | Captured hardware |
|---|---|---|
| 472.12 | 742156EF66B59B7FCDC69649B55D3BF2984E987C12AD63BEFAE97C49581B51E8 | TITAN Xp |
| 516.94 | C3E1D9B94D4313D5384B2D6B8855924F92EEEDDD34D34E076144CBFDC4FC5ADD | TITAN Xp and RTX 3090 Ti |

On 472.12 the descriptors at image-relative addresses 0x86DE20 and 0x86DE40 register the legacy GET and SET commands. Their handlers 0x4A44EC and 0x4A4D40 select a 52-byte policy row and dispatch to class slots +0x38 and +0x40. Constructor 0x4A1FA4 copies six bytes of input to object +0x74. Common INFO 0x4A4058 copies those bytes to row +0x20. The common GET and SET implementations 0x4A3FB8 and 0x4A42C0 serialize or validate the scalar at row +4. Type 3 retains those methods. Type 0's GET at 0x6553A0 also serializes a distinct 40-byte derived block from object +0x320. Its SET at 0x6555DC operates on the scalar and auxiliary or derived state. The derived path is gated by object +0x2EC, which mapped to zero in the captured TITAN row.

On 516.94 the corresponding GET and SET handlers are at 0x250800 and 0x251150. The base constructor copies the six bytes to object +0x74, which the INFO getter exports at row +0x20. Type 3 retains the common scalar GET/SET pair 0x2501A0 and 0x250510. Type 0 also handles its separate derived block through 0x6B4B90 and 0x6B4E10. That class-specific gate was zero on both tested boards.

TITAN Xp policy 2 reported 43/7 samples, Q12 bounds 3072/4224, and an ordinary 250000 mW request on 472.12. The archived packet SHA-256 is 86E94D3C362D331E34608C2AAC25B83FAC088F61FBA6F66D1E946069F969CE6A. The 516.94 repeat packet SHA-256 values are 4BE0152E747447B37FF863F56BA7914A55667DFDA81F723811532A7C56E00954 for TITAN Xp and F07FDF67E6E06745C2B14E4018CDEF93C911534220915521A70FC520AA7B2F06 for RTX 3090 Ti. These findings cover the known CONTROL pair. Other interfaces and physical closed-loop behavior remain unqualified.
