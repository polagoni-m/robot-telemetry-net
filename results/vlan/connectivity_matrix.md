Rows = source, columns = destination. `ok` = replies (5 pings), `--` = no reply.
Expected: same VLAN always; VLAN 10 <-> 20 via r1; VLAN 30 isolated.

| from \ to | h10a | h20a | h30a | h10b | h20b | h30b | gw10 | gw20 |
|---|---|---|---|---|---|---|---|---|
| h10a |  | ok | -- | ok | ok | -- | ok | ok |
| h20a | ok |  | -- | ok | ok | -- | ok | ok |
| h30a | -- | -- |  | -- | -- | ok | -- | -- |
| h10b | ok | ok | -- |  | ok | -- | ok | ok |
| h20b | ok | ok | -- | ok |  | -- | ok | ok |
| h30b | -- | -- | ok | -- | -- |  | -- | -- |

42 pairs, 42 as expected.
