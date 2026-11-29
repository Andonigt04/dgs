# Módulo network — VPC, subredes y security groups para el clúster y MongoDB (§3.8, P8).

terraform {
  required_providers {
    aws = { source = "hashicorp/aws", version = "~> 5.0" }
  }
}

variable "region" {
  type    = string
  default = "us-east-1"
}

provider "aws" {
  region = var.region
}

resource "aws_vpc" "dgs" {
  cidr_block           = "10.0.0.0/16"
  enable_dns_support   = true
  enable_dns_hostnames = true

  tags = { Name = "dgs-vpc" }
}

resource "aws_subnet" "dgs" {
  count                   = 3
  vpc_id                  = aws_vpc.dgs.id
  cidr_block              = cidrsubnet(aws_vpc.dgs.cidr_block, 8, count.index)
  # Public IPs ON PURPOSE: the zones receive player UDP directly on 24425. The alternative (private
  # subnets + a UDP NLB in front) is a design change that has not been made or measured.
  # trivy:ignore:AWS-0164
  map_public_ip_on_launch = true

  tags = { Name = "dgs-subnet-${count.index}" }
}

resource "aws_internet_gateway" "dgs" {
  vpc_id = aws_vpc.dgs.id

  tags = { Name = "dgs-igw" }
}

resource "aws_route_table" "dgs" {
  vpc_id = aws_vpc.dgs.id

  route {
    cidr_block = "0.0.0.0/0"
    gateway_id = aws_internet_gateway.dgs.id
  }
}

resource "aws_route_table_association" "dgs" {
  count          = 3
  subnet_id      = aws_subnet.dgs[count.index].id
  route_table_id = aws_route_table.dgs.id
}

# Security group del clúster.
#
# ⚠️ ONLY THE PLAYER-FACING PORTS ARE PUBLIC. This once opened 24424-24430, TCP and UDP, to 0.0.0.0/0 —
# which put the validator (24427/24428), persistence (24429) and the social node (24430) on the internet.
# Those are node-only ports (their only callers are other nodes, see k8s/network/policies.yaml). Since
# the player ports exist (include/dgs/player_listener.h) the head's 24424 is node-only too: players use
# the PLAYER ports — head 24434 (zone discovery), social 24440 (chat), world 24441 (clock), all
# server-authenticated TLS with a fixed packet list — plus the zones' game plane (24425/udp).
# (The ports moved from 424xx: that range is inside Linux's ephemeral range, 32768-60999.)
resource "aws_security_group" "dgs" {
  name        = "dgs-sg"
  description = "DGS cluster: public player ports + zone UDP, node-only ports inside the VPC"
  vpc_id      = aws_vpc.dgs.id

  ingress {
    description = "player port: head 24434 (zone discovery)"
    from_port   = 24434
    to_port     = 24434
    protocol    = "tcp"
    cidr_blocks = ["0.0.0.0/0"]
  }
  ingress {
    description = "player ports: social 24440 (chat), world 24441 (clock)"
    from_port   = 24440
    to_port     = 24441
    protocol    = "tcp"
    cidr_blocks = ["0.0.0.0/0"]
  }
  ingress {
    description = "zone_node: UDP game plane (players)"
    from_port   = 24425
    to_port     = 24425
    protocol    = "udp"
    cidr_blocks = ["0.0.0.0/0"]
  }
  ingress {
    description = "node-only ports (head, validator, persistence, social, world) from inside the VPC"
    from_port   = 24424
    to_port     = 24431
    protocol    = "-1"
    cidr_blocks = ["10.0.0.0/16"]
  }
  ingress {
    description = "MongoDB, VPC only"
    from_port   = 27017
    to_port     = 27017
    protocol    = "tcp"
    cidr_blocks = ["10.0.0.0/16"]
  }
  ingress {
    description = "Kubernetes API"
    from_port   = 443
    to_port     = 443
    protocol    = "tcp"
    cidr_blocks = ["0.0.0.0/0"]
  }
  # Egress: anything inside the VPC; outside it only what a node needs — HTTPS (registry, AWS APIs,
  # Sigstore/Rekor for image verification), DNS and NTP — plus UDP back to players on the game port.
  # (Was `-1` to 0.0.0.0/0.) UNTESTED against a real AWS account, like the rest of this module.
  egress {
    description = "intra-VPC"
    from_port   = 0
    to_port     = 0
    protocol    = "-1"
    cidr_blocks = ["10.0.0.0/16"]
  }
  egress {
    description = "HTTPS: image registry, AWS APIs, Sigstore"
    from_port   = 443
    to_port     = 443
    protocol    = "tcp"
    cidr_blocks = ["0.0.0.0/0"]  # trivy:ignore:AWS-0104 registries and AWS endpoints have no fixed CIDR
  }
  egress {
    description = "DNS"
    from_port   = 53
    to_port     = 53
    protocol    = "udp"
    cidr_blocks = ["0.0.0.0/0"]  # trivy:ignore:AWS-0104 resolvers
  }
  egress {
    description = "NTP"
    from_port   = 123
    to_port     = 123
    protocol    = "udp"
    cidr_blocks = ["0.0.0.0/0"]  # trivy:ignore:AWS-0104 time sync
  }
  egress {
    description = "zone_node UDP replies to players (any address, by definition)"
    from_port   = 1024
    to_port     = 65535
    protocol    = "udp"
    cidr_blocks = ["0.0.0.0/0"]  # trivy:ignore:AWS-0104 players are anywhere
  }
}

output "vpc_id" {
  value = aws_vpc.dgs.id
}

output "subnet_ids" {
  value = aws_subnet.dgs[*].id
}

output "security_group_id" {
  value = aws_security_group.dgs.id
}
