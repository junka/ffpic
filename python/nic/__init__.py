"""Neural image codec (NIC) training package for ffpic.

Training and the reference coder live here in PyTorch.  The C decoder in
coding/ consumes the weights and integer CDF tables written by nic.export and
must reproduce the bitstreams written by nic.codec bit for bit.
"""
