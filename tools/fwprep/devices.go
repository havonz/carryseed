// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	_ "embed"
	"encoding/json"
	"fmt"
	"os"
	"path"
)

// The models Carryseed offers (devices.json, which says where its numbers are from): the one
// table install, the identity and the registry read here, the VM's scripts read as
// /opt/idroid/devices.json (docker/devices.py) and the Mac app reads from its Resources.
//
//go:embed devices.json
var devicesJSON []byte

// The generation whose trees leave chosen's chip and board numbers for the table to fill, and
// whose firmware has an ExclaveOS cryptex (the iPhone Duo's, and the phones of its year).
const x1Generation = "arm64e_x1"

type modelMember struct {
	Name   string `json:"name"`
	Size   uint64 `json:"size"`
	Packed uint64 `json:"packed"` // a compressed member's: its size in the IPSW
}

type deviceModel struct {
	Versions   []deviceModel `json:"versions"`
	Identifier string        `json:"identifier"`
	Name       string        `json:"name"`
	Family     string        `json:"family"`
	Board      string        `json:"board"`
	ChipID     uint32        `json:"chipID"`
	BoardID    uint32        `json:"boardID"`
	OS         struct {
		Name    string `json:"name"`
		Version string `json:"version"`
		Build   string `json:"build"`
	} `json:"os"`
	Generation string `json:"generation"`
	IPSW       struct {
		URL        string       `json:"url"`
		Size       int64        `json:"size"`
		DeviceTree modelMember  `json:"deviceTree"`
		System     modelMember  `json:"system"`
		Cryptex    *modelMember `json:"cryptex"`
		AppCryptex *modelMember `json:"appCryptex"`
		Exclave    *modelMember `json:"exclave"`
	} `json:"ipsw"`
	// A model Apple publishes no IPSW of (the Apple TV): its full OTA update instead (ota.go).
	OTA *struct {
		URL        string      `json:"url"`
		Size       int64       `json:"size"`
		SHA1       string      `json:"sha1"` // base64, as Apple's update service gives it
		DeviceTree modelMember `json:"deviceTree"`
	} `json:"ota"`
	Panel struct {
		Width  int `json:"width"`
		Height int `json:"height"`
		PPI    int `json:"ppi"`
		Scale  int `json:"scale"`
	} `json:"panel"`
	Capabilities struct {
		Rotation   bool `json:"rotation"`
		Camera     bool `json:"camera"`
		AppInstall bool `json:"appInstall"`
		Packages   bool `json:"packages"`
		HomeSwipe  bool `json:"homeSwipe"`
	} `json:"capabilities"`
}

type modelTable struct {
	Generations map[string]struct {
		Name        string   `json:"name"`
		CPUFeatures []string `json:"cpuFeatures"`
	} `json:"generations"`
	Devices []deviceModel `json:"devices"`
}

// One VM runs a single model/build. Keep the hardware and capabilities from
// the parent model when selecting a different firmware for it.
func (m *deviceModel) selectBuild(build string) bool {
	if build == m.OS.Build {
		return true
	}
	for _, version := range m.Versions {
		if version.OS.Build == build {
			m.OS, m.IPSW, m.OTA = version.OS, version.IPSW, version.OTA
			return true
		}
	}
	return false
}

// The table, and its models by identifier. A table that does not parse is a build's mistake.
var models, modelsByID = func() (modelTable, map[string]*deviceModel) {
	var t modelTable
	if err := json.Unmarshal(devicesJSON, &t); err != nil {
		panic(fmt.Sprintf("devices.json: %v", err))
	}
	by := map[string]*deviceModel{}
	for i := range t.Devices {
		by[t.Devices[i].Identifier] = &t.Devices[i]
	}
	if build := os.Getenv("IDROID_BUILD"); build != "" {
		id := os.Getenv("IDROID_DEVICE")
		if id == "" {
			id = phoneDevice
		}
		if by[id] == nil || !by[id].selectBuild(build) {
			fmt.Fprintf(os.Stderr, "unknown firmware %s for %s\n", build, id)
			os.Exit(1)
		}
	}
	return t, by
}()

// x1Model is the table's model of this identifier where it is of the x1 generation.
func x1Model(identifier string) *deviceModel {
	if m := modelsByID[identifier]; m != nil && m.Generation == x1Generation {
		return m
	}
	return nil
}

// firmware is what install reads of the model's IPSW, or of its OTA update.
func (m *deviceModel) firmware() firmwareSet {
	if o := m.OTA; o != nil {
		return firmwareSet{
			ota:            path.Base(o.URL),
			otaSize:        o.Size,
			deviceTree:     path.Base(o.DeviceTree.Name),
			deviceTreeSize: o.DeviceTree.Size,
		}
	}
	f := firmwareSet{
		ipswSize:       m.IPSW.Size,
		systemImage:    m.IPSW.System.Name,
		systemSize:     m.IPSW.System.Size,
		deviceTree:     path.Base(m.IPSW.DeviceTree.Name),
		deviceTreeSize: m.IPSW.DeviceTree.Size,
	}
	if c := m.IPSW.Cryptex; c != nil {
		f.cryptexImage, f.cryptexSize = c.Name, c.Size
	}
	if a := m.IPSW.AppCryptex; a != nil {
		f.appCryptexImage, f.appCryptexSize = a.Name, a.Size
	}
	if e := m.IPSW.Exclave; e != nil {
		f.exclave = ipswMember{e.Name, e.Size, true}
	}
	return f
}
