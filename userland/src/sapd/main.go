// Command sapd signs Apple Media Services request data with a FairPlay SAP
// (Mescal) session on 127.0.0.1. The device has no working hardware FairPlay,
// so the signature comes from Apple's macOS x86 CoreFP running under Unicorn
// (ipatool internal/sap). build.sh compiles this file as cmd/sapd inside a
// copy of the ipatool v2.7.0 module because internal/ packages are only
// importable from there.
//
// POST /sign takes the raw bytes to sign and returns the raw signature.
package main

import (
	"context"
	"encoding/hex"
	"errors"
	"flag"
	"io"
	"log"
	"net"
	"net/http"
	"os"
	"path/filepath"
	"sync"
	"time"

	"github.com/majd/ipatool/v2/internal/sap"
	"github.com/majd/ipatool/v2/internal/sap/assets"
)

const (
	setupURL       = "https://fpinit.itunes.apple.com/v1/signSapSetup/legacy"
	certificateURL = "https://s.mzstatic.com/sap/setupCert.plist"
	sapVersion     = 200
	maxInput       = 1 << 20
	setupTimeout   = 5 * time.Minute
)

type service struct {
	hardwareID []byte

	mu     sync.Mutex
	signer sap.ActionSigner
}

// current returns the live signer, running the SAP setup handshake with
// Apple first when there is none. Callers wait while a setup is in progress.
func (s *service) current() (sap.ActionSigner, error) {
	s.mu.Lock()
	defer s.mu.Unlock()

	if s.signer != nil {
		return s.signer, nil
	}

	start := time.Now()
	ctx, cancel := context.WithTimeout(context.Background(), setupTimeout)
	defer cancel()

	signer, err := sap.NewSigner(ctx, sap.Config{
		SetupURL:       setupURL,
		CertificateURL: certificateURL,
		Version:        sapVersion,
		HardwareID:     s.hardwareID,
	})
	if err != nil {
		return nil, err
	}

	log.Printf("SAP session ready in %v", time.Since(start).Round(time.Millisecond))
	s.signer = signer

	return signer, nil
}

func (s *service) discard(signer sap.ActionSigner) {
	s.mu.Lock()
	if s.signer == signer {
		s.signer = nil
	}
	s.mu.Unlock()

	_ = signer.Close()
}

// sign retries once on a fresh SAP session when the current one fails.
func (s *service) sign(input []byte) ([]byte, error) {
	signer, err := s.current()
	if err != nil {
		return nil, err
	}

	signature, err := signer.Sign(input)
	if err == nil {
		return signature, nil
	}

	log.Printf("sign: %v; rebuilding SAP session", err)
	s.discard(signer)

	if signer, err = s.current(); err != nil {
		return nil, err
	}

	return signer.Sign(input)
}

// warm sets up the SAP session in the background so the first request does
// not pay for it. At boot the network may come up later than sapd, so it
// keeps retrying until one setup succeeds.
func (s *service) warm() {
	delay := 5 * time.Second
	for {
		_, err := s.current()
		if err == nil {
			return
		}

		log.Printf("SAP setup: %v; retrying in %v", err, delay)
		time.Sleep(delay)
		delay = min(2*delay, time.Minute)
	}
}

func (s *service) handleSign(w http.ResponseWriter, r *http.Request) {
	start := time.Now()

	input, err := io.ReadAll(http.MaxBytesReader(w, r.Body, maxInput))
	if err != nil {
		http.Error(w, err.Error(), http.StatusRequestEntityTooLarge)
		return
	}

	if len(input) == 0 {
		http.Error(w, "empty body", http.StatusBadRequest)
		return
	}

	signature, err := s.sign(input)
	if err != nil {
		log.Printf("sign %d bytes: %v", len(input), err)
		http.Error(w, err.Error(), http.StatusServiceUnavailable)
		return
	}

	w.Header().Set("Content-Type", "application/octet-stream")
	_, _ = w.Write(signature)
	log.Printf("signed %d bytes -> %d bytes in %v", len(input), len(signature), time.Since(start).Round(time.Millisecond))
}

// useHome points HOME, and with it os.UserCacheDir, at the directory that
// holds the Apple asset cache. Without -home, a sapd-home directory next to
// the executable is used when present; an explicit -home directory is created
// when missing so ipatool can populate the cache on first network boot.
func useHome(home string) error {
	explicit := home != ""
	if !explicit {
		executable, err := os.Executable()
		if err != nil {
			return err
		}

		candidate := filepath.Join(filepath.Dir(executable), "sapd-home")
		if info, err := os.Stat(candidate); err != nil || !info.IsDir() {
			return nil
		}

		home = candidate
	}

	home, err := filepath.Abs(home)
	if err != nil {
		return err
	}

	if explicit {
		if err := os.MkdirAll(home, 0o700); err != nil {
			return err
		}
	}

	log.Printf("HOME=%s", home)

	return os.Setenv("HOME", home)
}

// listen retries because loopback may not be configured yet when sapd is
// started early in boot.
func listen(address string) net.Listener {
	for logged := false; ; logged = true {
		listener, err := net.Listen("tcp", address)
		if err == nil {
			return listener
		}

		if !logged {
			log.Printf("listen %s: %v; retrying every second", address, err)
		}

		time.Sleep(time.Second)
	}
}

func main() {
	address := flag.String("listen", "127.0.0.1:8099", "address to serve POST /sign on")
	home := flag.String("home", "", "HOME for the ipatool cache (default: sapd-home next to the executable, if present)")
	hardwareID := flag.String("hwid", "020000000001", "SAP hardware ID in hex, 1 to 20 bytes")
	prefetch := flag.Bool("prefetch", false, "download and verify the Apple SAP assets into the cache, then exit")
	flag.Parse()

	log.SetPrefix("sapd: ")
	log.SetFlags(log.LstdFlags | log.Lmicroseconds | log.Lmsgprefix)

	if err := useHome(*home); err != nil {
		log.Fatalf("set HOME: %v", err)
	}

	if *prefetch {
		if _, err := assets.Load(context.Background()); err != nil {
			log.Fatalf("load Apple SAP assets: %v", err)
		}

		log.Print("Apple SAP assets are cached")

		return
	}

	id, err := hex.DecodeString(*hardwareID)
	if err != nil || len(id) == 0 || len(id) > 20 {
		log.Fatalf("invalid -hwid %q", *hardwareID)
	}

	svc := &service{hardwareID: id}
	mux := http.NewServeMux()
	mux.HandleFunc("POST /sign", svc.handleSign)

	listener := listen(*address)
	log.Printf("listening on %s", listener.Addr())

	go svc.warm()

	server := &http.Server{Handler: mux, ReadHeaderTimeout: 10 * time.Second}
	if err := server.Serve(listener); err != nil && !errors.Is(err, http.ErrServerClosed) {
		log.Fatal(err)
	}
}
