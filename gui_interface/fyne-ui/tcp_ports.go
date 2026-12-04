package main

import (
	"fmt"
	"strconv"
	"strings"
)

// parseTCPPorts checks the TNC ports typed in Settings > TCP Ports (issue
// #722) before they go to the engine.  The rules are the engine's own
// (ui_comm_tcp_ports_problem): the ARQ base port takes base and base+1
// (control and data), so it stops at 65534, and the broadcast port must be
// neither.  The engine checks again, along with the clash with its UI port,
// which only it knows; this is here so the usual mistakes get a clear
// message instead of "engine rejected command".
func parseTCPPorts(arqText, bcastText string) (arq, bcast int, err error) {
	arq, err = strconv.Atoi(strings.TrimSpace(arqText))
	if err != nil || arq < 1 || arq > 65534 {
		return 0, 0, fmt.Errorf("the ARQ base port must be a number from 1 to 65534 (its data port is base + 1)")
	}
	bcast, err = strconv.Atoi(strings.TrimSpace(bcastText))
	if err != nil || bcast < 1 || bcast > 65535 {
		return 0, 0, fmt.Errorf("the broadcast port must be a number from 1 to 65535")
	}
	if bcast == arq || bcast == arq+1 {
		return 0, 0, fmt.Errorf("the broadcast port must not be %d or %d, the ARQ control and data ports", arq, arq+1)
	}
	return arq, bcast, nil
}
