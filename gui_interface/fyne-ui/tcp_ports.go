package main

import (
	"fmt"
	"strconv"
	"strings"
)

// tcpPortsMode is what Settings > TCP Ports can do with the current link.
type tcpPortsMode int

const (
	tcpPortsDisconnected tcpPortsMode = iota // nothing to send to
	tcpPortsLocal                            // the engine in this process: ports known, answer immediate
	tcpPortsRemote                           // a remote engine: ports unknown, answer comes as a reply
)

// tcpPortsDialogMode picks the mode.  A link that is not up is disconnected
// whatever the Local/Remote choice says: a local engine still starting, or
// one that failed to start, must not be described as a remote one.
func tcpPortsDialogMode(connected, remote, isEngine bool) tcpPortsMode {
	switch {
	case !connected:
		return tcpPortsDisconnected
	case isEngine && !remote:
		return tcpPortsLocal
	case remote:
		return tcpPortsRemote
	default:
		return tcpPortsDisconnected
	}
}

// commandReplyMessage is what the operator is told about a remote engine's
// reply: text for the log ("" for nothing), and whether to show it too.
// Accepted commands stay quiet, except set_tcp_ports, whose dialog already
// closed with "sent".  An engine older than the named reply sends no command
// name, so its refusals are reported without one.
func commandReplyMessage(e CommandReplyEvent) (text string, popup bool) {
	if e.Command == "set_tcp_ports" {
		if e.OK {
			return "The remote engine saved the TCP ports. It uses them when it restarts.", true
		}
		return "The remote engine did not save the TCP ports: one of them is its UI port, " +
			"or its mercury.ini cannot be written. Its log says which.", true
	}
	if e.OK {
		return "", false
	}
	if e.Command == "set_answer_bw500" {
		return answerBW500Unsaved, true
	}
	if e.Command == "" {
		return fmt.Sprintf("The remote engine refused a command (code %d).", e.Code), false
	}
	return fmt.Sprintf("The remote engine refused %s (code %d).", e.Command, e.Code), false
}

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
