resource "helm_release" "filelb" {
  name  = "filelb"
  chart = "../filelb"

  set {
    name  = "proxy.image"
    value = "proxy:v1"
  }
}