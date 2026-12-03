// SPDX-License-Identifier: MIT

package main

import (
	"sync"

	"github.com/noon-at-cgn/geforce-sriov/internal/driver"
	"github.com/noon-at-cgn/geforce-sriov/internal/elfpatch"
)

// elfPatcher adapts internal/elfpatch to driver.Patcher.
// It remembers the last elfpatch.PatchSite slice returned by PatchObject so
// CompareText preserves unexported function-offset metadata needed for
// link-time .text shift resolution against linked nvidia.ko.
type elfPatcher struct {
	mu        sync.Mutex
	lastSites []elfpatch.PatchSite
}

var _ driver.Patcher = (*elfPatcher)(nil)

func newELFPatcher() *elfPatcher {
	return &elfPatcher{}
}

func (p *elfPatcher) PatchObject(data []byte, plan driver.PatchPlan) (*driver.PatchResult, error) {
	ep := elfpatch.PatchPlan{
		Major:               plan.Major,
		NeedVFCount:         plan.NeedVFCount,
		VFCountCfg:          plan.VFCountCfg,
		KeepBootDisplay:     plan.KeepBootDisplay,
		LiveMigration:       plan.LiveMigration,
		DCUnlocks:           plan.DCUnlocks,
		BlackwellMIG:        plan.BlackwellMIG,
		HetShortfall:        plan.HetShortfall,
		SkipBinaryScheduler: plan.SkipBinaryScheduler,
		P2P:                 plan.P2P,
	}
	res, err := elfpatch.PatchObject(data, ep)
	if err != nil {
		return nil, err
	}

	p.mu.Lock()
	p.lastSites = append([]elfpatch.PatchSite(nil), res.Sites...)
	p.mu.Unlock()

	sites := make([]driver.PatchSite, len(res.Sites))
	for i, s := range res.Sites {
		sites[i] = driver.PatchSite{
			Name:        s.Name,
			FileOffset:  s.FileOffset,
			TextOffset:  s.TextOffset,
			Width:       s.Width,
			Function:    s.Function,
			Patched:     s.Patched,
			OldBytes:    append([]byte(nil), s.OldBytes...),
			NewBytes:    append([]byte(nil), s.NewBytes...),
			RelaOffset:  s.RelaOffset,
			RelaOffsets: append([]uint64(nil), s.RelaOffsets...),
		}
	}
	return &driver.PatchResult{
		Data:         res.Data,
		Sites:        sites,
		PatchsetHash: res.PatchsetHash,
	}, nil
}

func (p *elfPatcher) PatchGrCaps(data []byte) ([]byte, string, error) {
	return elfpatch.PatchGrCaps(data)
}

func (p *elfPatcher) CompareText(stockKO, patchedKO []byte, sites []driver.PatchSite) error {
	p.mu.Lock()
	cached := p.lastSites
	p.mu.Unlock()

	epSites := make([]elfpatch.PatchSite, len(sites))
	for i, s := range sites {
		if matched, ok := matchCachedSite(cached, s); ok {
			epSites[i] = matched
			continue
		}
		epSites[i] = elfpatch.PatchSite{
			Name:        s.Name,
			FileOffset:  s.FileOffset,
			TextOffset:  s.TextOffset,
			Width:       s.Width,
			Function:    s.Function,
			Patched:     s.Patched,
			OldBytes:    append([]byte(nil), s.OldBytes...),
			NewBytes:    append([]byte(nil), s.NewBytes...),
			RelaOffset:  s.RelaOffset,
			RelaOffsets: append([]uint64(nil), s.RelaOffsets...),
		}
	}
	return elfpatch.CompareText(stockKO, patchedKO, epSites)
}

func (p *elfPatcher) ABICheck(coreKO string, modules []string, symversPath, wantVermagic string) error {
	return elfpatch.ABICheck(coreKO, modules, symversPath, wantVermagic)
}

func matchCachedSite(cached []elfpatch.PatchSite, s driver.PatchSite) (elfpatch.PatchSite, bool) {
	for _, c := range cached {
		if c.Name == s.Name && c.FileOffset == s.FileOffset && c.TextOffset == s.TextOffset && c.Width == s.Width {
			return c, true
		}
	}
	return elfpatch.PatchSite{}, false
}
