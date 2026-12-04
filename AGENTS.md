# GitHubSim development

Use the canonical checkout at `/home/voc/projects/snodec/GitHubSim`. Build the simulator in `/home/voc/projects/snodec/build/codex/GitHubSim/contract-y` and core-ci in `/home/voc/projects/snodec/build/codex/core-ci/contract-y`. Read Packages, core-ci and registry checkouts in place.

Keep GitHub run state in the simulator and Contract Y behavior in the core-ci profile. Register routes on the router supplied by the caller. Keep the SNode.C instance options that startup reads registered before `init()`. Start the event loop after the selected WebApp has its routes and listener.

The committed formatting modules discover C++ under `src/` and CMake files in the project root and `cmake/`. The shared format accepts the blank lines used in SNode.C. Keep blank lines between definitions and route registrations, and group statements by their role inside each handler.
