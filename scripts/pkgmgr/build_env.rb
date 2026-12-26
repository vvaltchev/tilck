# SPDX-License-Identifier: BSD-2-Clause

#
# What a package publishes to its dependents when it is used as a build
# dependency.
#
# Providers describe *what* they offer (include dirs, lib dirs, pkg-config
# dirs, extra environment variables); consumers decide *how* to spell it:
# kconfig wants HOSTCFLAGS/HOSTLDFLAGS as make variables, autotools wants
# CPPFLAGS in the environment, meson wants something else again.
#
# Keeping the data neutral is what makes merging possible at all. A
# rendered string can only be replaced: two providers each handing over
# "HOSTCFLAGS=-I..." end up on the same `make` command line, where GNU
# make keeps the last assignment and silently drops the first provider's
# include paths. A list can be combined, and the rendering happens once,
# at the end, with every path present.
#
# The merge is order-preserving and de-duplicating: a dependency reached
# through two different paths contributes its paths once, in the position
# where it was first seen.
#
# No Package objects, no filesystem, no global state.
#

class BuildEnv

  # Two providers disagreeing on the value of the same environment
  # variable. Silently keeping one of them is how a package ends up
  # built against a dependency nobody selected.
  class ConflictError < StandardError; end

  attr_reader :include_dirs, :lib_dirs, :pkg_config_dirs, :bin_dirs
  attr_reader :extra_env

  def initialize(include_dirs: [], lib_dirs: [], pkg_config_dirs: [],
                 bin_dirs: [], extra_env: {})

    @include_dirs    = BuildEnv.normalize(include_dirs)
    @lib_dirs        = BuildEnv.normalize(lib_dirs)
    @pkg_config_dirs = BuildEnv.normalize(pkg_config_dirs)
    @bin_dirs        = BuildEnv.normalize(bin_dirs)
    @extra_env       = extra_env.map { |k, v| [k.to_s, v.to_s] }.to_h.freeze

    freeze
  end

  # Accept a single Pathname/String or a list of them. Values are
  # stringified (Pathname doesn't survive a `system()` env hash) and
  # de-duplicated, keeping the first occurrence.
  def self.normalize(v)
    return [].freeze if v.nil?
    list = v.is_a?(Array) ? v : [v]
    return list.map { |x| x.to_s }.uniq.freeze
  end

  def self.empty = new

  def empty?
    return @include_dirs.empty? && @lib_dirs.empty? &&
           @pkg_config_dirs.empty? && @bin_dirs.empty? &&
           @extra_env.empty?
  end

  # Combine two build environments, `self`'s entries first. Consumers
  # merge their nearest dependencies first, so a direct dependency's
  # include paths come ahead of the transitive ones.
  def merge(other)

    return self if other.nil? || other.empty?
    return other if empty?

    env = @extra_env.dup

    for k, v in other.extra_env
      if env.key?(k) && env[k] != v
        raise ConflictError,
              "Conflicting value for #{k}: '#{env[k]}' vs '#{v}'"
      end
      env[k] = v
    end

    return BuildEnv.new(
      include_dirs:    @include_dirs    + other.include_dirs,
      lib_dirs:        @lib_dirs        + other.lib_dirs,
      pkg_config_dirs: @pkg_config_dirs + other.pkg_config_dirs,
      bin_dirs:        @bin_dirs        + other.bin_dirs,
      extra_env:       env,
    )
  end

  # --- Rendered forms: pick the one the consumer's build system wants ---

  def cflags = @include_dirs.map { |d| "-I#{d}" }.join(" ")
  def ldflags = @lib_dirs.map { |d| "-L#{d}" }.join(" ")

  # Environment for a child process. PKG_CONFIG_PATH and PATH go in front of
  # what `base` has. In a build that is what a door around this one put
  # there, and the shell's PATH: a PKG_CONFIG_PATH of the shell's does not
  # get that far (BaseEnv).
  def env(base = ENV)

    e = @extra_env.dup

    if !@pkg_config_dirs.empty?
      parts = @pkg_config_dirs.dup
      inherited = base["PKG_CONFIG_PATH"]
      parts << inherited if inherited && !inherited.empty?
      e["PKG_CONFIG_PATH"] = parts.join(":")
    end

    # A dependency that ships a tool the build INVOKES — ninja, meson,
    # pkg-config, glib-compile-resources — has to be reachable by name,
    # because build systems look for those on PATH and not through any
    # variable we could set. Publishing the directory keeps that a
    # property of the dependency rather than something each consumer
    # arranges for itself.
    if !@bin_dirs.empty?
      parts = @bin_dirs.dup
      inherited = base["PATH"]
      parts << inherited if inherited && !inherited.empty?
      e["PATH"] = parts.join(":")
    end

    return e
  end

  # Make variables for kconfig's host tools (mconf, conf, lxdialog), as
  # used by `make menuconfig` in busybox and u-boot. A variable is only
  # emitted when we have something to say: passing an empty
  # HOSTCFLAGS= on the command line would override the Makefile's own
  # value with nothing.
  # The same interface with every token resolved: what a build that
  # sets real environment variables, or a shell that is about to run
  # menuconfig, needs. `ctx` is anything that answers expand(str) --
  # a Recipe::Ctx, or the package's BuildCtx.
  #
  # What is published is written with tokens so that it can be
  # computed without the publisher installed and hashed without naming
  # a machine; this is where the two worlds meet.
  def expand(ctx)
    return BuildEnv.new(
      include_dirs:    @include_dirs.map { |d| ctx.expand(d) },
      lib_dirs:        @lib_dirs.map { |d| ctx.expand(d) },
      pkg_config_dirs: @pkg_config_dirs.map { |d| ctx.expand(d) },
      bin_dirs:        @bin_dirs.map { |d| ctx.expand(d) },
      extra_env:       @extra_env.transform_values { |v| ctx.expand(v) },
    )
  end

  def kconfig_make_vars

    vars = []
    vars << "HOSTCFLAGS=#{cflags}" if !@include_dirs.empty?
    vars << "HOSTLDFLAGS=#{ldflags}" if !@lib_dirs.empty?

    return vars
  end
end
